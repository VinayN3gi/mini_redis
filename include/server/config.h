#pragma once

#include "storage/wal.h"
#include "utils/logger.h"

#include <filesystem>
#include <cstddef>

namespace miniredis::server {

struct ServerConfig {
    unsigned short port{6379};
    unsigned int max_clients{100};
    unsigned int worker_threads{4};
    unsigned int max_pending_connections{100};
    unsigned int expiration_cleanup_interval_ms{100};
    utils::LogLevel log_level{utils::LogLevel::Info};
    std::filesystem::path data_directory{"./data"};
    bool wal_enabled{true};
    std::filesystem::path wal_path{"data/appendonly.aof"};
    storage::WalSyncPolicy wal_sync_policy{storage::WalSyncPolicy::Always};
    std::size_t wal_max_record_size{storage::kDefaultMaximumWalRecordSize};
};

ServerConfig LoadServerConfig(const std::filesystem::path& file_path);

}  // namespace miniredis::server
