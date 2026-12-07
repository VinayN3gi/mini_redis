#include "server/tcp_server.h"

#include <gtest/gtest.h>

#include <atomic>
#include <exception>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <winsock2.h>

namespace {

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
    explicit RunningServer(miniredis::utils::Logger& logger)
        : server_(0, logger) {
        server_.Start();
        thread_ = std::thread([this] {
            try {
                server_.Run(shutdown_requested_);
            } catch (...) {
                server_error_ = std::current_exception();
            }
        });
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
    }

    bool HasError() const {
        return server_error_ != nullptr;
    }

private:
    std::atomic_bool shutdown_requested_{false};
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
    miniredis::server::TCPServer server(0, logger_);

    ASSERT_NO_THROW(server.Start());
    EXPECT_NE(server.GetBoundPort(), 0);
}

TEST_F(WinsockTest, HandlesMultipleSequentialClients) {
    RunningServer server(logger_);

    {
        TestClient client(server.Port());
        client.SendRaw("*1\r\n$4\r\nPING\r\n");
        EXPECT_EQ(client.ReadLine(), "+COMMAND RECEIVED");
    }
    {
        TestClient client(server.Port());
        client.SendRaw("*2\r\n$3\r\nGET\r\n$3\r\nkey\r\n");
        EXPECT_EQ(client.ReadLine(), "+COMMAND RECEIVED");
    }

    server.Stop();
    EXPECT_FALSE(server.HasError());

    miniredis::server::TCPServer restarted(server.Port(), logger_);
    EXPECT_NO_THROW(restarted.Start());
}

TEST_F(WinsockTest, ProcessesMultipleRequestsFromOneWrite) {
    RunningServer server(logger_);
    TestClient client(server.Port());

    client.SendRaw("*2\r\n$3\r\nGET\r\n$3\r\nkey\r\n"
                   "*3\r\n$3\r\nSET\r\n$3\r\nkey\r\n$5\r\nvalue\r\n");

    EXPECT_EQ(client.ReadLine(), "+COMMAND RECEIVED");
    EXPECT_EQ(client.ReadLine(), "+COMMAND RECEIVED");
    server.Stop();
    EXPECT_FALSE(server.HasError());
}

TEST_F(WinsockTest, ProcessesARequestFragmentedAcrossWrites) {
    RunningServer server(logger_);
    TestClient client(server.Port());

    client.SendRaw("*2\r");
    client.SendRaw("\n$4\r\nPI");
    client.SendRaw("NG\r\n$4\r\nname\r\n");

    EXPECT_EQ(client.ReadLine(), "+COMMAND RECEIVED");
    server.Stop();
    EXPECT_FALSE(server.HasError());
}

TEST_F(WinsockTest, HandlesDisconnectedClientAndContinuesServing) {
    RunningServer server(logger_);

    {
        TestClient disconnected_client(server.Port());
    }
    {
        TestClient client(server.Port());
        client.SendRaw("*1\r\n$4\r\nPING\r\n");
        EXPECT_EQ(client.ReadLine(), "+COMMAND RECEIVED");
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
        client.SendRaw("*1\r\n$4\r\nPING\r\n");
        EXPECT_EQ(client.ReadLine(), "+COMMAND RECEIVED");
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

    miniredis::server::TCPServer server(ntohs(address.sin_port), logger_);
    EXPECT_THROW(server.Start(), std::runtime_error);
}

}  // namespace
