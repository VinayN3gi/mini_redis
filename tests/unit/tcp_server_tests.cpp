#include "database/database.h"
#include "server/tcp_server.h"
#include "storage/snapshot.h"
#include "storage/wal.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <initializer_list>
#include <latch>
#include <optional>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>
#include <winsock2.h>

namespace {

class TemporaryDirectory {
public:
    TemporaryDirectory() {
        static std::atomic_uint64_t sequence{0};
        const auto stamp = std::chrono::steady_clock::now()
                               .time_since_epoch()
                               .count();
        path_ = std::filesystem::temp_directory_path() /
                ("miniredis-server-test-" + std::to_string(stamp) + "-" +
                 std::to_string(sequence.fetch_add(1)));
        std::filesystem::create_directories(path_);
    }

    ~TemporaryDirectory() {
        std::error_code error;
        std::filesystem::remove_all(path_, error);
    }

    std::filesystem::path WalPath() const {
        return path_ / "appendonly.aof";
    }

    std::filesystem::path SnapshotPath() const {
        return path_ / "dump.rdb";
    }

private:
    std::filesystem::path path_;
};

class TestClient {
public:
    explicit TestClient(unsigned short port) {
        socket_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (socket_ == INVALID_SOCKET) {
            throw std::runtime_error("Test client socket creation failed.");
        }

        try {
            const DWORD timeout_ms = 3000;
            if (setsockopt(socket_, SOL_SOCKET, SO_RCVTIMEO,
                           reinterpret_cast<const char*>(&timeout_ms),
                           sizeof(timeout_ms)) == SOCKET_ERROR) {
                throw std::runtime_error("Test client timeout setup failed.");
            }

            sockaddr_in address{};
            address.sin_family = AF_INET;
            address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            address.sin_port = htons(port);
            if (connect(socket_, reinterpret_cast<const sockaddr*>(&address),
                        sizeof(address)) == SOCKET_ERROR) {
                throw std::runtime_error("Test client connection failed.");
            }
        } catch (...) {
            closesocket(socket_);
            socket_ = INVALID_SOCKET;
            throw;
        }
    }

    ~TestClient() {
        if (socket_ != INVALID_SOCKET) {
            closesocket(socket_);
        }
    }

    TestClient(const TestClient&) = delete;
    TestClient& operator=(const TestClient&) = delete;

    void SendCommand(std::initializer_list<std::string_view> arguments) {
        std::string request = "*" + std::to_string(arguments.size()) + "\r\n";
        for (const std::string_view argument : arguments) {
            request += "$" + std::to_string(argument.size()) + "\r\n";
            request.append(argument);
            request.append("\r\n");
        }
        SendRaw(request);
    }

    void SendRaw(std::string_view message) {
        std::size_t sent = 0;
        while (sent < message.size()) {
            const int result = send(
                socket_, message.data() + sent,
                static_cast<int>(message.size() - sent), 0);
            if (result == SOCKET_ERROR || result == 0) {
                throw std::runtime_error("Test client send failed.");
            }
            sent += static_cast<std::size_t>(result);
        }
    }

    std::int64_t ReadInteger() {
        const std::string line = ReadLine();
        if (line.empty() || line.front() != ':') {
            throw std::runtime_error("Expected a RESP integer response.");
        }
        return std::stoll(line.substr(1));
    }

    std::optional<std::string> ReadBulkString() {
        const std::string header = ReadLine();
        if (header == "$-1") {
            return std::nullopt;
        }
        if (header.empty() || header.front() != '$') {
            throw std::runtime_error("Expected a RESP bulk string response.");
        }

        const std::size_t length = std::stoull(header.substr(1));
        std::string value(length, '\0');
        ReadExact(value.data(), value.size());

        char terminator[2]{};
        ReadExact(terminator, sizeof(terminator));
        if (terminator[0] != '\r' || terminator[1] != '\n') {
            throw std::runtime_error("Bulk string response is missing CRLF.");
        }
        return value;
    }

    std::string ReadLine() {
        std::string line;
        char character = '\0';
        while (true) {
            const int result = recv(socket_, &character, 1, 0);
            if (result != 1) {
                throw std::runtime_error("Test client response read failed.");
            }
            if (character == '\n') {
                if (!line.empty() && line.back() == '\r') {
                    line.pop_back();
                }
                return line;
            }
            line.push_back(character);
        }
    }

private:
    void ReadExact(char* destination, std::size_t size) {
        std::size_t received = 0;
        while (received < size) {
            const int result = recv(
                socket_, destination + received,
                static_cast<int>(size - received), 0);
            if (result == SOCKET_ERROR || result == 0) {
                throw std::runtime_error("Test client response read failed.");
            }
            received += static_cast<std::size_t>(result);
        }
    }

    SOCKET socket_{INVALID_SOCKET};
};

class ScopedTestSocket {
public:
    explicit ScopedTestSocket(SOCKET socket) : socket_(socket) {}

    ~ScopedTestSocket() {
        if (socket_ != INVALID_SOCKET) {
            closesocket(socket_);
        }
    }

    ScopedTestSocket(const ScopedTestSocket&) = delete;
    ScopedTestSocket& operator=(const ScopedTestSocket&) = delete;

    [[nodiscard]] SOCKET Get() const noexcept {
        return socket_;
    }

private:
    SOCKET socket_;
};

class RunningServer {
public:
    explicit RunningServer(miniredis::utils::Logger& logger,
                           std::size_t worker_threads = 4,
                           std::size_t max_clients = 100,
                           std::size_t max_pending_connections = 100)
        : owned_database_(std::make_unique<miniredis::database::Database>()),
          database_(owned_database_.get()),
          server_(0, logger, *database_, worker_threads, max_clients,
                  max_pending_connections) {
        Start();
    }

    RunningServer(miniredis::utils::Logger& logger,
                  miniredis::database::Database& database,
                  std::size_t worker_threads = 4,
                  std::size_t max_clients = 100,
                  std::size_t max_pending_connections = 100)
        : database_(&database),
          server_(0, logger, *database_, worker_threads, max_clients,
                  max_pending_connections) {
        Start();
    }

    ~RunningServer() {
        Stop();
    }

    RunningServer(const RunningServer&) = delete;
    RunningServer& operator=(const RunningServer&) = delete;

    unsigned short Port() const {
        return server_.GetBoundPort();
    }

    void Stop() {
        shutdown_requested_.store(true, std::memory_order_relaxed);
        if (thread_.joinable()) {
            thread_.join();
        }
        database_->Shutdown();
    }

    bool HasError() const {
        return server_error_ != nullptr;
    }

private:
    void Start() {
        server_.Start();
        thread_ = std::thread([this] {
            try {
                server_.Run(shutdown_requested_);
            } catch (...) {
                server_error_ = std::current_exception();
            }
        });
    }

    std::atomic_bool shutdown_requested_{false};
    std::unique_ptr<miniredis::database::Database> owned_database_;
    miniredis::database::Database* database_;
    miniredis::server::TCPServer server_;
    std::thread thread_;
    std::exception_ptr server_error_;
};

class WinsockTest : public testing::Test {
protected:
    WinsockTest() {
        logger_.Initialize(miniredis::utils::LogLevel::Error);
    }

    miniredis::server::WinsockSession winsock_session_;
    miniredis::utils::Logger logger_;
};

TEST(WinsockSessionTest, InitializesWinsockVersion22) {
    EXPECT_NO_THROW({
        miniredis::server::WinsockSession winsock_session;
    });
}

TEST_F(WinsockTest, ServerStartsAndBindsAnAvailablePort) {
    miniredis::database::Database database;
    miniredis::server::TCPServer server(0, logger_, database);

    ASSERT_NO_THROW(server.Start());
    EXPECT_NE(server.GetBoundPort(), 0);
}

TEST_F(WinsockTest, HandlesMultipleSequentialClients) {
    RunningServer server(logger_);

    {
        TestClient client(server.Port());
        client.SendCommand({"SET", "name", "Vinay"});
        EXPECT_EQ(client.ReadLine(), "+OK");
    }
    {
        TestClient client(server.Port());
        client.SendCommand({"GET", "name"});
        EXPECT_EQ(client.ReadBulkString(), std::optional<std::string>{"Vinay"});
    }

    server.Stop();
    EXPECT_FALSE(server.HasError());

    miniredis::database::Database restarted_database;
    miniredis::server::TCPServer restarted(server.Port(), logger_,
                                           restarted_database);
    EXPECT_NO_THROW(restarted.Start());
}

TEST_F(WinsockTest, RecoversWalBeforeAcceptingClientCommands) {
    TemporaryDirectory directory;
    {
        miniredis::database::Database initial(
            std::chrono::milliseconds{5},
            std::make_unique<miniredis::storage::WriteAheadLog>(
                directory.WalPath(),
                miniredis::storage::WalSyncPolicy::Always, 1024 * 1024));
        initial.Set("before-start", "recovered");
        initial.Shutdown();
    }

    miniredis::database::Database recovered(
        std::chrono::milliseconds{5},
        std::make_unique<miniredis::storage::WriteAheadLog>(
            directory.WalPath(), miniredis::storage::WalSyncPolicy::Always,
            1024 * 1024));
    ASSERT_TRUE(recovered.RecoveryStats().has_value());
    ASSERT_EQ(recovered.RecoveryStats()->records_processed, 1);
    RunningServer server(logger_, recovered);
    TestClient client(server.Port());
    client.SendCommand({"GET", "before-start"});

    EXPECT_EQ(client.ReadBulkString(),
              std::optional<std::string>{"recovered"});
    server.Stop();
    EXPECT_FALSE(server.HasError());
}

TEST_F(WinsockTest, SavesSnapshotAndRestoresItBeforeServingClients) {
    TemporaryDirectory directory;
    {
        miniredis::database::Database database(
            std::chrono::milliseconds{5},
            std::make_unique<miniredis::storage::WriteAheadLog>(
                directory.WalPath(),
                miniredis::storage::WalSyncPolicy::Always, 1024 * 1024),
            std::make_unique<miniredis::storage::SnapshotStore>(
                directory.SnapshotPath()));
        RunningServer server(logger_, database);
        TestClient client(server.Port());
        client.SendCommand({"SET", "server-snapshot", "recovered"});
        EXPECT_EQ(client.ReadLine(), "+OK");
        client.SendCommand({"SAVE"});
        EXPECT_EQ(client.ReadLine(), "+OK");
        server.Stop();
        EXPECT_FALSE(server.HasError());
    }

    miniredis::database::Database recovered(
        std::chrono::milliseconds{5},
        std::make_unique<miniredis::storage::WriteAheadLog>(
            directory.WalPath(), miniredis::storage::WalSyncPolicy::Always,
            1024 * 1024),
        std::make_unique<miniredis::storage::SnapshotStore>(
            directory.SnapshotPath()));
    ASSERT_TRUE(recovered.SnapshotRecovery().metadata.has_value());
    RunningServer server(logger_, recovered);
    TestClient client(server.Port());
    client.SendCommand({"GET", "server-snapshot"});

    EXPECT_EQ(client.ReadBulkString(),
              std::optional<std::string>{"recovered"});
    server.Stop();
    EXPECT_FALSE(server.HasError());
}

TEST_F(WinsockTest, ReturnsAnErrorWhenWalAppendFails) {
    TemporaryDirectory directory;
    miniredis::database::Database database(
        std::chrono::milliseconds{5},
        std::make_unique<miniredis::storage::WriteAheadLog>(
            directory.WalPath(), miniredis::storage::WalSyncPolicy::Always,
            1024 * 1024));
    database.Shutdown();
    RunningServer server(logger_, database);
    TestClient client(server.Port());
    client.SendCommand({"SET", "not-written", "value"});

    EXPECT_EQ(
        client.ReadLine(),
        "-MISCONF MiniRedis is unable to persist writes to the WAL");
    EXPECT_FALSE(database.Get("not-written").has_value());
    server.Stop();
    EXPECT_FALSE(server.HasError());
}

TEST_F(WinsockTest, ProcessesMultipleRequestsFromOneWrite) {
    RunningServer server(logger_);
    TestClient client(server.Port());

    client.SendRaw("*3\r\n$3\r\nSET\r\n$3\r\nkey\r\n$5\r\nvalue\r\n"
                   "*2\r\n$3\r\nGET\r\n$3\r\nkey\r\n"
                   "*2\r\n$3\r\nDEL\r\n$3\r\nkey\r\n"
                   "*2\r\n$3\r\nGET\r\n$3\r\nkey\r\n");

    EXPECT_EQ(client.ReadLine(), "+OK");
    EXPECT_EQ(client.ReadBulkString(), std::optional<std::string>{"value"});
    EXPECT_EQ(client.ReadInteger(), 1);
    EXPECT_FALSE(client.ReadBulkString().has_value());
    server.Stop();
    EXPECT_FALSE(server.HasError());
}

TEST_F(WinsockTest, ProcessesCommandsFromMultipleClientsConcurrently) {
    constexpr std::size_t kClientCount = 8;
    RunningServer server(logger_, kClientCount, 16, 16);
    std::latch clients_connected{kClientCount};
    std::latch start_commands{1};
    std::latch sets_completed{kClientCount};
    std::latch start_gets{1};
    std::atomic<int> errors{0};
    std::vector<std::thread> clients;
    clients.reserve(kClientCount);

    for (std::size_t index = 0; index < kClientCount; ++index) {
        clients.emplace_back([&, index] {
            bool reported_connected = false;
            bool reported_set = false;
            try {
                TestClient client(server.Port());
                const std::string value = "client-" + std::to_string(index);
                clients_connected.count_down();
                reported_connected = true;
                start_commands.wait();

                client.SendCommand({"SET", "shared", value});
                if (client.ReadLine() != "+OK") {
                    errors.fetch_add(1, std::memory_order_relaxed);
                }
                sets_completed.count_down();
                reported_set = true;
                start_gets.wait();

                client.SendCommand({"GET", "shared"});
                const auto result = client.ReadBulkString();
                if (!result.has_value() ||
                    result->rfind("client-", 0) != 0) {
                    errors.fetch_add(1, std::memory_order_relaxed);
                }
            } catch (const std::exception&) {
                errors.fetch_add(1, std::memory_order_relaxed);
                if (!reported_connected) {
                    clients_connected.count_down();
                }
                if (!reported_set) {
                    sets_completed.count_down();
                }
            }
        });
    }

    clients_connected.wait();
    start_commands.count_down();
    sets_completed.wait();
    start_gets.count_down();
    for (std::thread& client : clients) {
        client.join();
    }

    EXPECT_EQ(errors.load(std::memory_order_relaxed), 0);
    TestClient verifier(server.Port());
    verifier.SendCommand({"GET", "shared"});
    const auto final_value = verifier.ReadBulkString();
    ASSERT_TRUE(final_value.has_value());
    EXPECT_TRUE(final_value->rfind("client-", 0) == 0);
    server.Stop();
    EXPECT_FALSE(server.HasError());
}

TEST_F(WinsockTest, ProcessesARequestFragmentedAcrossWrites) {
    RunningServer server(logger_);
    TestClient client(server.Port());

    client.SendRaw("*3\r");
    client.SendRaw("\n$3\r\nSET\r\n$4\r\nna");
    client.SendRaw("me\r\n$5\r\nAlice\r\n");

    EXPECT_EQ(client.ReadLine(), "+OK");
    server.Stop();
    EXPECT_FALSE(server.HasError());
}

TEST_F(WinsockTest, ExpiresKeysThroughTheTcpServer) {
    using namespace std::chrono_literals;
    RunningServer server(logger_);
    TestClient client(server.Port());

    client.SendCommand({"SET", "session", "Vinay", "EX", "1"});
    EXPECT_EQ(client.ReadLine(), "+OK");
    client.SendCommand({"GET", "session"});
    EXPECT_EQ(client.ReadBulkString(), std::optional<std::string>{"Vinay"});
    client.SendCommand({"TTL", "session"});
    const std::int64_t ttl = client.ReadInteger();
    EXPECT_GE(ttl, 0);
    EXPECT_LE(ttl, 1);

    std::this_thread::sleep_for(1100ms);
    client.SendCommand({"GET", "session"});
    EXPECT_FALSE(client.ReadBulkString().has_value());
    client.SendCommand({"EXISTS", "session"});
    EXPECT_EQ(client.ReadInteger(), 0);
    client.SendCommand({"TTL", "session"});
    EXPECT_EQ(client.ReadInteger(), -2);

    server.Stop();
    EXPECT_FALSE(server.HasError());
}

TEST_F(WinsockTest, IdleClientDoesNotBlockOtherClientsAndShutdownClosesIt) {
    RunningServer server(logger_, 2, 8, 8);
    TestClient idle_client(server.Port());
    idle_client.SendCommand({"PING"});
    EXPECT_EQ(idle_client.ReadLine(), "+PONG");

    TestClient active_client(server.Port());
    active_client.SendCommand({"PING"});
    EXPECT_EQ(active_client.ReadLine(), "+PONG");

    server.Stop();
    EXPECT_THROW(idle_client.ReadLine(), std::runtime_error);
    EXPECT_FALSE(server.HasError());
}

TEST_F(WinsockTest, EnforcesMaximumClientLimitAndReleasesSlots) {
    RunningServer server(logger_, 1, 1, 1);
    {
        TestClient idle_client(server.Port());
        idle_client.SendCommand({"PING"});
        EXPECT_EQ(idle_client.ReadLine(), "+PONG");
        TestClient rejected_client(server.Port());
        EXPECT_THROW(rejected_client.ReadLine(), std::runtime_error);
    }
    bool slot_released = false;
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::seconds{2};
    while (!slot_released && std::chrono::steady_clock::now() < deadline) {
        try {
            TestClient next_client(server.Port());
            next_client.SendCommand({"PING"});
            slot_released = next_client.ReadLine() == "+PONG";
        } catch (const std::runtime_error&) {
            std::this_thread::sleep_for(std::chrono::milliseconds{20});
        }
    }
    EXPECT_TRUE(slot_released);
    server.Stop();
    EXPECT_FALSE(server.HasError());
}

TEST_F(WinsockTest, ClosesAcceptedSocketWhenPendingQueueIsFull) {
    RunningServer server(logger_, 1, 10, 1);
    TestClient active_client(server.Port());
    active_client.SendCommand({"PING"});
    EXPECT_EQ(active_client.ReadLine(), "+PONG");
    TestClient queued_client(server.Port());
    TestClient rejected_client(server.Port());

    EXPECT_THROW(rejected_client.ReadLine(), std::runtime_error);
    server.Stop();
    EXPECT_THROW(active_client.ReadLine(), std::runtime_error);
    EXPECT_THROW(queued_client.ReadLine(), std::runtime_error);
    EXPECT_FALSE(server.HasError());
}

TEST_F(WinsockTest, HandlesDisconnectedClientAndContinuesServing) {
    RunningServer server(logger_);

    {
        TestClient disconnected_client(server.Port());
    }
    {
        TestClient client(server.Port());
        client.SendCommand({"PING"});
        EXPECT_EQ(client.ReadLine(), "+PONG");
    }

    server.Stop();
    EXPECT_FALSE(server.HasError());
}

TEST_F(WinsockTest, ReturnsProtocolErrorForMalformedRequest) {
    RunningServer server(logger_);
    {
        TestClient client(server.Port());
        client.SendRaw("?invalid\r\n");
        EXPECT_EQ(client.ReadLine(),
                  "-ERR Protocol error: unsupported RESP type prefix");
    }
    {
        TestClient client(server.Port());
        client.SendCommand({"PING"});
        EXPECT_EQ(client.ReadLine(), "+PONG");
    }

    server.Stop();
    EXPECT_FALSE(server.HasError());
}

TEST_F(WinsockTest, ReportsBindFailureWhenPortIsAlreadyReserved) {
    ScopedTestSocket reserved_socket(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    ASSERT_NE(reserved_socket.Get(), INVALID_SOCKET);

    const BOOL exclusive_address_use = TRUE;
    ASSERT_NE(setsockopt(reserved_socket.Get(), SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                         reinterpret_cast<const char*>(&exclusive_address_use),
                         sizeof(exclusive_address_use)),
              SOCKET_ERROR);

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    ASSERT_NE(bind(reserved_socket.Get(),
                   reinterpret_cast<const sockaddr*>(&address), sizeof(address)),
              SOCKET_ERROR);

    int address_length = sizeof(address);
    ASSERT_NE(getsockname(reserved_socket.Get(),
                          reinterpret_cast<sockaddr*>(&address), &address_length),
              SOCKET_ERROR);

    miniredis::database::Database database;
    miniredis::server::TCPServer server(ntohs(address.sin_port), logger_,
                                        database);
    EXPECT_THROW(server.Start(), std::runtime_error);
}

}  // namespace
