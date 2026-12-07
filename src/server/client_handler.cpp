#include "server/client_handler.h"

#include <array>
#include <string>
#include <string_view>

namespace miniredis::server {
namespace {

constexpr long kSocketPollMicroseconds = 100000;

}  // namespace

ClientHandler::ClientHandler(SOCKET client_socket, utils::Logger& logger,
                             const std::atomic_bool& shutdown_requested)
    : client_socket_(client_socket),
      logger_(logger),
      shutdown_requested_(shutdown_requested) {}

ClientHandler::~ClientHandler() {
    if (client_socket_ != INVALID_SOCKET) {
        closesocket(client_socket_);
    }
}

void ClientHandler::Handle() {
    logger_.Info("Client connected.");
    std::array<char, 1024> buffer{};
    std::string pending_data;

    while (!shutdown_requested_.load(std::memory_order_relaxed)) {
        fd_set readable_sockets;
        FD_ZERO(&readable_sockets);
        FD_SET(client_socket_, &readable_sockets);
        timeval timeout{0, kSocketPollMicroseconds};

        const int ready = select(0, &readable_sockets, nullptr, nullptr, &timeout);
        if (ready == 0) {
            continue;
        }
        if (ready == SOCKET_ERROR) {
            logger_.Error("Client socket select failed with Winsock error " +
                          std::to_string(WSAGetLastError()) + ".");
            return;
        }

        const int received =
            recv(client_socket_, buffer.data(), static_cast<int>(buffer.size()), 0);
        if (received == 0) {
            logger_.Info("Client disconnected.");
            return;
        }
        if (received == SOCKET_ERROR) {
            logger_.Error("Client receive failed with Winsock error " +
                          std::to_string(WSAGetLastError()) + ".");
            return;
        }

        pending_data.append(buffer.data(), static_cast<std::size_t>(received));
        std::size_t processed = 0;
        while (true) {
            const std::size_t line_end = pending_data.find('\n', processed);
            if (line_end == std::string::npos) {
                break;
            }

            std::string message = pending_data.substr(processed, line_end - processed);
            if (!message.empty() && message.back() == '\r') {
                message.pop_back();
            }
            logger_.Info("Received from client: " + message);

            const std::string response = "MiniRedis received: " + message + "\r\n";
            if (!SendAll(response.data(), response.size())) {
                return;
            }
            processed = line_end + 1;
        }

        if (processed > 0) {
            pending_data.erase(0, processed);
        }
    }
}

bool ClientHandler::SendAll(const char* data, std::size_t size) {
    std::size_t sent = 0;
    while (sent < size) {
        const std::size_t remaining = size - sent;
        const int chunk_size = remaining > 0x7fffffff
                                   ? 0x7fffffff
                                   : static_cast<int>(remaining);
        const int result = send(client_socket_, data + sent, chunk_size, 0);
        if (result == SOCKET_ERROR || result == 0) {
            logger_.Error("Client send failed with Winsock error " +
                          std::to_string(WSAGetLastError()) + ".");
            return false;
        }
        sent += static_cast<std::size_t>(result);
    }
    return true;
}

}  // namespace miniredis::server
