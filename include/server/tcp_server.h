#pragma once

#include "server/thread_pool.h"
#include "utils/logger.h"

#include <atomic>
#include <cstddef>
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
              database::Database& database,
              std::size_t worker_threads = 4,
              std::size_t max_clients = 100,
              std::size_t max_pending_connections = 100);
    ~TCPServer();

    TCPServer(const TCPServer&) = delete;
    TCPServer& operator=(const TCPServer&) = delete;

    void Start();
    void Run(const std::atomic_bool& shutdown_requested);

    [[nodiscard]] unsigned short GetBoundPort() const noexcept;

private:
    void CloseListeningSocket() noexcept;
    void DispatchClient(SOCKET client_socket);
    [[nodiscard]] bool ReserveClientSlot() noexcept;
    void StopClientHandling();
    void LogTaskFailure(std::exception_ptr error);

    WinsockSession winsock_session_;
    utils::Logger& logger_;
    database::Database& database_;
    unsigned short requested_port_;
    const std::size_t max_clients_;
    unsigned short bound_port_{0};
    SOCKET listening_socket_{INVALID_SOCKET};
    bool started_{false};
    std::atomic<std::size_t> active_clients_{0};
    std::atomic_bool client_shutdown_requested_{false};
    ThreadPool thread_pool_;
};

}  // namespace miniredis::server
