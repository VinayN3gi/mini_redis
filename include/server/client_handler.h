#pragma once

#include "utils/logger.h"

#include <atomic>
#include <cstddef>
#include <winsock2.h>

namespace miniredis::database {
class Database;
}

namespace miniredis::server {

class ClientHandler {
public:
    ClientHandler(SOCKET client_socket, utils::Logger& logger,
                  database::Database& database,
                  const std::atomic_bool& shutdown_requested);
    ~ClientHandler();

    ClientHandler(const ClientHandler&) = delete;
    ClientHandler& operator=(const ClientHandler&) = delete;

    void Handle();

private:
    bool SendAll(const char* data, std::size_t size);

    SOCKET client_socket_;
    utils::Logger& logger_;
    database::Database& database_;
    const std::atomic_bool& shutdown_requested_;
};

}  // namespace miniredis::server
