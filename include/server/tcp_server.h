#pragma once

#include "utils/logger.h"

#include <atomic>
#include <winsock2.h>

namespace miniredis::database {
class Database;
}

namespace miniredis::server {

class WinsockSession {
public:
    WinsockSession();
    ~WinsockSession();

    WinsockSession(const WinsockSession&) = delete;
    WinsockSession& operator=(const WinsockSession&) = delete;

private:
    bool initialized_{false};
};

class TCPServer {
public:
    TCPServer(unsigned short port, utils::Logger& logger,
              database::Database& database);
    ~TCPServer();

    TCPServer(const TCPServer&) = delete;
    TCPServer& operator=(const TCPServer&) = delete;

    void Start();
    void Run(const std::atomic_bool& shutdown_requested);

    [[nodiscard]] unsigned short GetBoundPort() const noexcept;

private:
    void CloseListeningSocket() noexcept;

    WinsockSession winsock_session_;
    utils::Logger& logger_;
    database::Database& database_;
    unsigned short requested_port_;
    unsigned short bound_port_{0};
    SOCKET listening_socket_{INVALID_SOCKET};
    bool started_{false};
};

}  // namespace miniredis::server
