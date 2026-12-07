#include "server/tcp_server.h"

#include "database/database.h"
#include "server/client_handler.h"

#include <exception>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>

namespace miniredis::server {
namespace {

constexpr long kSocketPollMicroseconds = 100000;

std::runtime_error WinsockFailure(const char* operation, int error_code) {
    return std::runtime_error(std::string(operation) +
                              " failed with Winsock error " +
                              std::to_string(error_code) + ".");
}

class ScopedSocket {
public:
    explicit ScopedSocket(SOCKET socket) : socket_(socket) {}
    ~ScopedSocket() {
        if (socket_ != INVALID_SOCKET) {
            closesocket(socket_);
        }
    }

    ScopedSocket(const ScopedSocket&) = delete;
    ScopedSocket& operator=(const ScopedSocket&) = delete;

    [[nodiscard]] SOCKET Get() const noexcept {
        return socket_;
    }

    SOCKET Release() noexcept {
        const SOCKET socket = socket_;
        socket_ = INVALID_SOCKET;
        return socket;
    }

private:
    SOCKET socket_;
};

class ActiveClientGuard {
public:
    explicit ActiveClientGuard(std::atomic<std::size_t>& active_clients)
        : active_clients_(active_clients) {}

    ~ActiveClientGuard() {
        active_clients_.fetch_sub(1, std::memory_order_relaxed);
    }

    ActiveClientGuard(const ActiveClientGuard&) = delete;
    ActiveClientGuard& operator=(const ActiveClientGuard&) = delete;

private:
    std::atomic<std::size_t>& active_clients_;
};

bool ConfigureClientSocket(SOCKET socket) {
    constexpr DWORD kSocketTimeoutMilliseconds = 5000;
    if (setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO,
                   reinterpret_cast<const char*>(&kSocketTimeoutMilliseconds),
                   sizeof(kSocketTimeoutMilliseconds)) == SOCKET_ERROR) {
        return false;
    }
    return setsockopt(socket, SOL_SOCKET, SO_SNDTIMEO,
                      reinterpret_cast<const char*>(&kSocketTimeoutMilliseconds),
                      sizeof(kSocketTimeoutMilliseconds)) != SOCKET_ERROR;
}

}  // namespace

WinsockSession::WinsockSession() {
    WSADATA data{};
    const int result = WSAStartup(MAKEWORD(2, 2), &data);
    if (result != 0) {
        throw WinsockFailure("WSAStartup", result);
    }
    initialized_ = true;

    if (LOBYTE(data.wVersion) != 2 || HIBYTE(data.wVersion) != 2) {
        WSACleanup();
        initialized_ = false;
        throw std::runtime_error("Winsock 2.2 is not available.");
    }
}

WinsockSession::~WinsockSession() {
    if (initialized_) {
        WSACleanup();
    }
}

TCPServer::TCPServer(unsigned short port, utils::Logger& logger,
                     database::Database& database,
                     std::size_t worker_threads,
                     std::size_t max_clients,
                     std::size_t max_pending_connections)
    : logger_(logger),
      database_(database),
      requested_port_(port),
      max_clients_(max_clients),
      thread_pool_(worker_threads, max_pending_connections,
                   [this](std::exception_ptr error) {
                       LogTaskFailure(std::move(error));
                   }) {
    if (max_clients_ == 0) {
        throw std::invalid_argument("Maximum client count must be positive.");
    }
}

TCPServer::~TCPServer() {
    client_shutdown_requested_.store(true, std::memory_order_relaxed);
    CloseListeningSocket();
    thread_pool_.Shutdown();
}

void TCPServer::Start() {
    if (started_) {
        throw std::logic_error("TCP server has already been started.");
    }
    if (client_shutdown_requested_.load(std::memory_order_relaxed)) {
        throw std::logic_error("TCP server cannot be restarted after shutdown.");
    }

    ScopedSocket listener(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    if (listener.Get() == INVALID_SOCKET) {
        throw WinsockFailure("socket", WSAGetLastError());
    }

    const BOOL reuse_address = TRUE;
    if (setsockopt(listener.Get(), SOL_SOCKET, SO_REUSEADDR,
                   reinterpret_cast<const char*>(&reuse_address),
                   sizeof(reuse_address)) == SOCKET_ERROR) {
        throw WinsockFailure("setsockopt", WSAGetLastError());
    }

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(requested_port_);
    if (bind(listener.Get(), reinterpret_cast<const sockaddr*>(&address),
             sizeof(address)) == SOCKET_ERROR) {
        throw WinsockFailure("bind", WSAGetLastError());
    }
    if (listen(listener.Get(), SOMAXCONN) == SOCKET_ERROR) {
        throw WinsockFailure("listen", WSAGetLastError());
    }

    int address_length = sizeof(address);
    if (getsockname(listener.Get(), reinterpret_cast<sockaddr*>(&address),
                    &address_length) == SOCKET_ERROR) {
        throw WinsockFailure("getsockname", WSAGetLastError());
    }

    bound_port_ = ntohs(address.sin_port);
    listening_socket_ = listener.Release();
    started_ = true;
    logger_.Info("TCP server listening on 127.0.0.1:" +
                 std::to_string(bound_port_) + ".");
}

void TCPServer::Run(const std::atomic_bool& shutdown_requested) {
    if (!started_) {
        throw std::logic_error("TCP server must be started before Run.");
    }

    try {
        while (!shutdown_requested.load(std::memory_order_relaxed) &&
               !client_shutdown_requested_.load(std::memory_order_relaxed)) {
            fd_set readable_sockets;
            FD_ZERO(&readable_sockets);
            FD_SET(listening_socket_, &readable_sockets);
            timeval timeout{0, kSocketPollMicroseconds};

            const int ready =
                select(0, &readable_sockets, nullptr, nullptr, &timeout);
            if (ready == 0) {
                continue;
            }
            if (ready == SOCKET_ERROR) {
                throw WinsockFailure("select", WSAGetLastError());
            }
            if (shutdown_requested.load(std::memory_order_relaxed) ||
                client_shutdown_requested_.load(std::memory_order_relaxed)) {
                break;
            }

            const SOCKET client_socket =
                accept(listening_socket_, nullptr, nullptr);
            if (client_socket == INVALID_SOCKET) {
                if (shutdown_requested.load(std::memory_order_relaxed)) {
                    break;
                }
                logger_.Warning("Accept failed with Winsock error " +
                                std::to_string(WSAGetLastError()) + ".");
                continue;
            }
            DispatchClient(client_socket);
        }
    } catch (...) {
        StopClientHandling();
        started_ = false;
        throw;
    }

    StopClientHandling();
    started_ = false;
    logger_.Info("TCP server stopped.");
}

unsigned short TCPServer::GetBoundPort() const noexcept {
    return bound_port_;
}

void TCPServer::CloseListeningSocket() noexcept {
    if (listening_socket_ != INVALID_SOCKET) {
        closesocket(listening_socket_);
        listening_socket_ = INVALID_SOCKET;
    }
}

void TCPServer::DispatchClient(SOCKET client_socket) {
    ScopedSocket accepted_socket(client_socket);
    if (!ConfigureClientSocket(accepted_socket.Get())) {
        logger_.Warning("Unable to configure accepted client socket; closing it. "
                        "Winsock error " +
                        std::to_string(WSAGetLastError()) + ".");
        return;
    }
    if (!ReserveClientSlot()) {
        logger_.Warning("Maximum client count reached; rejecting connection.");
        return;
    }

    bool slot_reserved = true;
    try {
        auto client = std::make_shared<ClientHandler>(
            accepted_socket.Get(), logger_, database_,
            client_shutdown_requested_);
        accepted_socket.Release();

        const bool submitted = thread_pool_.Submit([this, client] {
            ActiveClientGuard active_client_guard(active_clients_);
            client->Handle();
        });
        slot_reserved = !submitted;
        if (!submitted) {
            active_clients_.fetch_sub(1, std::memory_order_relaxed);
            slot_reserved = false;
            logger_.Warning("Pending connection queue is full; rejecting "
                            "connection.");
        }
    } catch (...) {
        if (slot_reserved) {
            active_clients_.fetch_sub(1, std::memory_order_relaxed);
        }
        throw;
    }
}

bool TCPServer::ReserveClientSlot() noexcept {
    std::size_t active = active_clients_.load(std::memory_order_relaxed);
    while (active < max_clients_) {
        if (active_clients_.compare_exchange_weak(
                active, active + 1, std::memory_order_relaxed)) {
            return true;
        }
    }
    return false;
}

void TCPServer::StopClientHandling() {
    client_shutdown_requested_.store(true, std::memory_order_relaxed);
    CloseListeningSocket();
    thread_pool_.Shutdown();
}

void TCPServer::LogTaskFailure(std::exception_ptr error) {
    try {
        if (error != nullptr) {
            std::rethrow_exception(error);
        }
    } catch (const std::exception& exception) {
        logger_.Error("Client worker failed: " + std::string(exception.what()));
    } catch (...) {
        logger_.Error("Client worker failed with a non-standard exception.");
    }
}

}  // namespace miniredis::server
