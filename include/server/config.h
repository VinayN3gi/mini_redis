#pragma once

#include "storage/wal.h"
#include "storage/storage_engine.h"
#include "utils/logger.h"

#include <filesystem>
#include <cstddef>
#include <string>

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
    bool snapshot_enabled{true};
    std::filesystem::path snapshot_path{"data/dump.rdb"};
    unsigned int snapshot_interval_seconds{300};
    bool snapshot_on_shutdown{true};
    unsigned int memtable_max_size_mb{64};
    unsigned int max_immutable_memtables{2};
    std::filesystem::path sstable_directory{"data/sstables"};
    unsigned int sstable_block_size_kb{4};
    bool sstable_checksum_enabled{true};
    bool compaction_enabled{true};
    std::string compaction_strategy{"leveled"};
    unsigned int level0_file_threshold{4};
    unsigned int level1_max_size_mb{256};
    unsigned int max_compaction_input_files{8};
    unsigned int compaction_interval_seconds{30};
    bool tombstone_cleanup_enabled{true};
};

ServerConfig LoadServerConfig(const std::filesystem::path& file_path);

}  // namespace miniredis::server
