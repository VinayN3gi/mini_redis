#include "server/tcp_server.h"

#include "database/database.h"
#include "server/client_handler.h"

#include <string>
#include <stdexcept>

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
                     database::Database& database)
    : logger_(logger), database_(database), requested_port_(port) {}

TCPServer::~TCPServer() {
    CloseListeningSocket();
}

void TCPServer::Start() {
    if (started_) {
        throw std::logic_error("TCP server has already been started.");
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
        while (!shutdown_requested.load(std::memory_order_relaxed)) {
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
            if (shutdown_requested.load(std::memory_order_relaxed)) {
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

            ClientHandler client(client_socket, logger_, database_,
                                 shutdown_requested);
            client.Handle();
        }
    } catch (...) {
        CloseListeningSocket();
        started_ = false;
        throw;
    }

    CloseListeningSocket();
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

}  // namespace miniredis::server
