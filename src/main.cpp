#include "database/database.h"
#include "server/tcp_server.h"
#include "server/config.h"
#include "utils/logger.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <exception>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <utility>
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
        auto snapshots = std::make_unique<miniredis::storage::SnapshotStore>(
            config.snapshot_path, config.wal_max_record_size);
        miniredis::storage::StorageEngineOptions storage_options;
        storage_options.sstable_directory = config.sstable_directory;
        storage_options.memtable_max_bytes =
            static_cast<std::size_t>(config.memtable_max_size_mb) *
            1024U * 1024U;
        storage_options.max_immutable_memtables =
            config.max_immutable_memtables;
        storage_options.sstable_block_size_bytes =
            static_cast<std::size_t>(config.sstable_block_size_kb) * 1024U;
        storage_options.sstable_checksum_enabled =
            config.sstable_checksum_enabled;
        storage_options.maximum_record_size = config.wal_max_record_size;
        storage_options.compaction_enabled = config.compaction_enabled;
        storage_options.level0_file_threshold =
            config.level0_file_threshold;
        storage_options.level1_max_size_bytes =
            static_cast<std::uint64_t>(config.level1_max_size_mb) *
            1024U * 1024U;
        storage_options.max_compaction_input_files =
            config.max_compaction_input_files;
        storage_options.compaction_interval =
            std::chrono::seconds{config.compaction_interval_seconds};
        storage_options.tombstone_cleanup_enabled =
            config.tombstone_cleanup_enabled;
        miniredis::database::Database database{
            std::chrono::milliseconds{config.expiration_cleanup_interval_ms},
            std::move(wal), std::move(snapshots), config.snapshot_enabled,
            std::chrono::seconds{config.snapshot_interval_seconds},
            config.snapshot_enabled && config.snapshot_on_shutdown,
            [&logger](std::string message) {
                logger.Error(std::move(message));
            },
            std::move(storage_options)};
        if (database.SnapshotRecovery().metadata.has_value()) {
            const auto& metadata = *database.SnapshotRecovery().metadata;
            logger.Info(
                "Snapshot recovery completed: records=" +
                std::to_string(metadata.record_count) +
                ", sequence=" + std::to_string(metadata.last_sequence) +
                ", used_backup=" +
                (database.SnapshotRecovery().used_backup ? "true" : "false") +
                ".");
        }
        if (database.SnapshotRecovery().invalid_primary ||
            database.SnapshotRecovery().invalid_backup) {
            logger.Warning(
                "An invalid snapshot was preserved; recovery used the next "
                "valid snapshot or WAL records.");
        }
        if (database.RecoveryStats().has_value()) {
            const miniredis::storage::WalRecoveryStats& stats =
                *database.RecoveryStats();
            logger.Info(
                "WAL recovery completed: records=" +
                std::to_string(stats.records_processed) +
                ", SET=" + std::to_string(stats.set_operations) +
                ", DEL=" + std::to_string(stats.delete_operations) +
                ", FLUSHDB=" + std::to_string(stats.flushdb_operations) +
                ", replayed=" + std::to_string(stats.records_replayed) +
                ", skipped=" + std::to_string(stats.records_skipped) +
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
