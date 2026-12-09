#include "database/database.h"
#include "server/tcp_server.h"
#include "server/config.h"
#include "utils/logger.h"

#include <atomic>
#include <chrono>
#include <exception>
#include <iostream>
#include <memory>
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
        std::unique_ptr<miniredis::storage::WriteAheadLog> wal;
        if (config.wal_enabled) {
            wal = std::make_unique<miniredis::storage::WriteAheadLog>(
                config.wal_path, config.wal_sync_policy,
                config.wal_max_record_size);
        }
        miniredis::database::Database database{
            std::chrono::milliseconds{config.expiration_cleanup_interval_ms},
            std::move(wal)};
        if (database.RecoveryStats().has_value()) {
            const miniredis::storage::WalRecoveryStats& stats =
                *database.RecoveryStats();
            logger.Info(
                "WAL recovery completed: records=" +
                std::to_string(stats.records_processed) +
                ", SET=" + std::to_string(stats.set_operations) +
                ", DEL=" + std::to_string(stats.delete_operations) +
                ", FLUSHDB=" + std::to_string(stats.flushdb_operations) +
                ", incomplete_trailing_record=" +
                (stats.incomplete_trailing_record ? "true" : "false") +
                ", corrupted_trailing_record=" +
                (stats.corrupted_trailing_record ? "true" : "false") + ".");
            if (stats.incomplete_trailing_record ||
                stats.corrupted_trailing_record) {
                logger.Warning(
                    "WAL recovery discarded an incomplete or corrupted "
                    "trailing record.");
            }
        }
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
            const std::exception_ptr server_error = std::current_exception();
            try {
                database.Shutdown();
            } catch (const std::exception& shutdown_error) {
                logger.Error("Database shutdown failed: " +
                             std::string(shutdown_error.what()));
            }
            std::rethrow_exception(server_error);
        }
        database.Shutdown();
        logger.Info("MiniRedis shut down cleanly.");
    } catch (const std::exception& error) {
        std::cerr << "MiniRedis failed: " << error.what() << '\n';
        return 1;
    }

    return 0;
}
