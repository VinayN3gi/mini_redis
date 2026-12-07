#include "database/database.h"
#include "server/tcp_server.h"
#include "server/config.h"
#include "utils/logger.h"

#include <atomic>
#include <chrono>
#include <iostream>
#include <stdexcept>
#include <windows.h>

namespace {

constexpr char kApplicationVersion[] = "0.1.0";
std::atomic_bool g_shutdown_requested{false};

BOOL WINAPI HandleConsoleControl(DWORD control_type) {
    switch (control_type) {
    case CTRL_C_EVENT:
    case CTRL_BREAK_EVENT:
    case CTRL_CLOSE_EVENT:
    case CTRL_LOGOFF_EVENT:
    case CTRL_SHUTDOWN_EVENT:
        g_shutdown_requested.store(true, std::memory_order_relaxed);
        return TRUE;
    default:
        return FALSE;
    }
}

class ConsoleControlHandler {
public:
    ConsoleControlHandler() {
        if (!SetConsoleCtrlHandler(HandleConsoleControl, TRUE)) {
            throw std::runtime_error("Unable to register console control handler.");
        }
    }

    ~ConsoleControlHandler() {
        SetConsoleCtrlHandler(HandleConsoleControl, FALSE);
    }

    ConsoleControlHandler(const ConsoleControlHandler&) = delete;
    ConsoleControlHandler& operator=(const ConsoleControlHandler&) = delete;
};

}  // namespace

int main() {
    std::cout << "  __  __ _       _ ____          _     \n"
                 " |  \\/  (_)_ __ (_)  _ \\ ___  __| |__  \n"
                 " | |\\/| | | '_ \\| | |_) / _ \\/ _` / __| \n"
                 " | |  | | | | | | |  _ <  __/ (_| \\__ \\ \n"
                 " |_|  |_|_|_| |_|_|_| \\_\\___|\\__,_|___/ \n"
                 "MiniRedis - A persistent key-value database\n";
    std::cout << "Version: " << kApplicationVersion << '\n';

    try {
        const miniredis::server::ServerConfig config =
            miniredis::server::LoadServerConfig("config/server.conf");
        miniredis::utils::Logger logger;
        logger.Initialize(config.log_level);

        ConsoleControlHandler console_control_handler;
        miniredis::database::Database database{
            std::chrono::milliseconds{config.expiration_cleanup_interval_ms}};
        miniredis::server::TCPServer server(
            config.port, logger, database, config.worker_threads,
            config.max_clients, config.max_pending_connections);
        server.Start();

        std::cout << "Server port: " << server.GetBoundPort() << '\n';
        std::cout << "Listening on 127.0.0.1:" << server.GetBoundPort() << '\n';
        logger.Info("MiniRedis started successfully.");
        try {
            server.Run(g_shutdown_requested);
        } catch (...) {
            database.Shutdown();
            throw;
        }
        database.Shutdown();
        logger.Info("MiniRedis shut down cleanly.");
    } catch (const std::exception& error) {
        std::cerr << "MiniRedis failed: " << error.what() << '\n';
        return 1;
    }

    return 0;
}
