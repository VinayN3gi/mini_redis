#include <winsock2.h>

#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

constexpr std::string_view kPingRequest = "*1\r\n$4\r\nPING\r\n";
constexpr std::string_view kPingResponse = "+PONG\r\n";

class WinsockSession {
public:
    WinsockSession() {
        WSADATA data{};
        const int result = WSAStartup(MAKEWORD(2, 2), &data);
        if (result != 0) {
            throw std::runtime_error("WSAStartup failed: " +
                                     std::to_string(result));
        }
    }

    ~WinsockSession() {
        WSACleanup();
    }

    WinsockSession(const WinsockSession&) = delete;
    WinsockSession& operator=(const WinsockSession&) = delete;
};

class Socket {
public:
    Socket() : socket_(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)) {
        if (socket_ == INVALID_SOCKET) {
            throw std::runtime_error("Unable to create benchmark socket.");
        }
    }

    ~Socket() {
        if (socket_ != INVALID_SOCKET) {
            closesocket(socket_);
        }
    }

    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;

    [[nodiscard]] SOCKET Get() const noexcept {
        return socket_;
    }

private:
    SOCKET socket_;
};

struct ClientResult {
    std::size_t completed_commands{0};
    std::int64_t latency_nanoseconds{0};
    std::size_t errors{0};
};

struct BenchmarkResult {
    std::size_t client_count{0};
    std::size_t simultaneous_clients{0};
    std::size_t completed_commands{0};
    std::size_t errors{0};
    std::int64_t latency_nanoseconds{0};
    double average_latency_microseconds{0};
    double throughput_requests_per_second{0};
};

bool SendAll(SOCKET socket, std::string_view data) {
    std::size_t sent = 0;
    while (sent < data.size()) {
        const int result = send(socket, data.data() + sent,
                                static_cast<int>(data.size() - sent), 0);
        if (result == SOCKET_ERROR || result == 0) {
            return false;
        }
        sent += static_cast<std::size_t>(result);
    }
    return true;
}

bool ReadExact(SOCKET socket, char* destination, std::size_t size) {
    std::size_t received = 0;
    while (received < size) {
        const int result =
            recv(socket, destination + received,
                 static_cast<int>(size - received), 0);
        if (result == SOCKET_ERROR || result == 0) {
            return false;
        }
        received += static_cast<std::size_t>(result);
    }
    return true;
}

ClientResult RunClient(unsigned short port, std::size_t commands_per_client) {
    ClientResult result;
    try {
        Socket client;
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = htons(port);
        if (connect(client.Get(), reinterpret_cast<const sockaddr*>(&address),
                    sizeof(address)) == SOCKET_ERROR) {
            throw std::runtime_error("Unable to connect to MiniRedis.");
        }

        char response[kPingResponse.size()]{};
        for (std::size_t index = 0; index < commands_per_client; ++index) {
            const auto start = std::chrono::steady_clock::now();
            if (!SendAll(client.Get(), kPingRequest) ||
                !ReadExact(client.Get(), response, sizeof(response)) ||
                std::string_view(response, sizeof(response)) != kPingResponse) {
                ++result.errors;
                break;
            }
            const auto finish = std::chrono::steady_clock::now();
            result.latency_nanoseconds +=
                std::chrono::duration_cast<std::chrono::nanoseconds>(finish - start)
                    .count();
            ++result.completed_commands;
        }
    } catch (const std::exception& error) {
        ++result.errors;
        std::cerr << "Benchmark client error: " << error.what() << '\n';
    }
    return result;
}

BenchmarkResult RunBenchmark(unsigned short port, std::size_t client_count,
                             std::size_t commands_per_client,
                             bool concurrent) {
    std::vector<ClientResult> client_results(client_count);
    const auto start = std::chrono::steady_clock::now();
    if (concurrent) {
        std::vector<std::thread> clients;
        clients.reserve(client_count);
        for (std::size_t index = 0; index < client_count; ++index) {
            clients.emplace_back([&, index] {
                client_results[index] = RunClient(port, commands_per_client);
            });
        }
        for (std::thread& client : clients) {
            client.join();
        }
    } else {
        for (ClientResult& result : client_results) {
            result = RunClient(port, commands_per_client);
        }
    }
    const auto finish = std::chrono::steady_clock::now();
    const double elapsed_seconds =
        std::chrono::duration<double>(finish - start).count();

    BenchmarkResult result;
    result.client_count = client_count;
    result.simultaneous_clients = concurrent ? client_count : 1;
    for (const ClientResult& client_result : client_results) {
        result.completed_commands += client_result.completed_commands;
        result.errors += client_result.errors;
        result.latency_nanoseconds += client_result.latency_nanoseconds;
    }
    if (result.completed_commands > 0) {
        result.average_latency_microseconds =
            static_cast<double>(result.latency_nanoseconds) /
            static_cast<double>(result.completed_commands) / 1000.0;
    }
    if (elapsed_seconds > 0) {
        result.throughput_requests_per_second =
            static_cast<double>(result.completed_commands) / elapsed_seconds;
    }
    return result;
}

template <typename Number>
Number ParsePositive(std::string_view text, const char* name) {
    Number value{};
    const auto parsed =
        std::from_chars(text.data(), text.data() + text.size(), value);
    if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() ||
        value == 0) {
        throw std::invalid_argument(std::string(name) +
                                    " must be a positive integer.");
    }
    return value;
}

void PrintResult(std::string_view mode, const BenchmarkResult& result) {
    std::cout << mode << ": clients=" << result.client_count
              << ", simultaneous_clients=" << result.simultaneous_clients
              << ", commands=" << result.completed_commands
              << ", average_latency_us="
              << result.average_latency_microseconds
              << ", throughput_rps="
              << result.throughput_requests_per_second
              << ", errors=" << result.errors << '\n';
}

}  // namespace

int main(int argc, char* argv[]) {
    try {
        if (argc > 4) {
            std::cerr << "Usage: miniredis_benchmark.exe [port] [clients] "
                         "[commands_per_client]\n";
            return 2;
        }
        const unsigned short port =
            argc > 1 ? ParsePositive<unsigned short>(argv[1], "port") : 6379;
        const std::size_t clients =
            argc > 2 ? ParsePositive<std::size_t>(argv[2], "clients") : 8;
        const std::size_t commands =
            argc > 3
                ? ParsePositive<std::size_t>(argv[3], "commands_per_client")
                : 100;
        const WinsockSession winsock;

        PrintResult("sequential",
                    RunBenchmark(port, clients, commands, false));
        PrintResult("concurrent",
                    RunBenchmark(port, clients, commands, true));
    } catch (const std::exception& error) {
        std::cerr << "Benchmark failed: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
