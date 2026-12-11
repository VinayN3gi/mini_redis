#include "server/config.h"
#include "utils/logger.h"

#include <gtest/gtest.h>

TEST(ConfigurationTest, DefaultsMatchServerConfiguration) {
    const miniredis::server::ServerConfig config{};

    EXPECT_EQ(config.port, 6379);
    EXPECT_EQ(config.max_clients, 100);
    EXPECT_EQ(config.worker_threads, 4);
    EXPECT_EQ(config.max_pending_connections, 100);
    EXPECT_EQ(config.expiration_cleanup_interval_ms, 100);
    EXPECT_EQ(config.log_level, miniredis::utils::LogLevel::Info);
    EXPECT_EQ(config.data_directory, std::filesystem::path{"./data"});
    EXPECT_TRUE(config.wal_enabled);
    EXPECT_EQ(config.wal_path,
              std::filesystem::path{"data/appendonly.aof"});
    EXPECT_EQ(config.wal_sync_policy,
              miniredis::storage::WalSyncPolicy::Always);
    EXPECT_EQ(config.wal_max_record_size,
              miniredis::storage::kDefaultMaximumWalRecordSize);
    EXPECT_TRUE(config.snapshot_enabled);
    EXPECT_EQ(config.snapshot_path, std::filesystem::path{"data/dump.rdb"});
    EXPECT_EQ(config.snapshot_interval_seconds, 300);
    EXPECT_TRUE(config.snapshot_on_shutdown);
    EXPECT_EQ(config.memtable_max_size_mb, 64);
    EXPECT_EQ(config.max_immutable_memtables, 2);
    EXPECT_EQ(config.sstable_directory,
              std::filesystem::path{"data/sstables"});
    EXPECT_EQ(config.sstable_block_size_kb, 4);
    EXPECT_TRUE(config.sstable_checksum_enabled);
}

TEST(ConfigurationTest, LoadsValuesFromServerConfigFile) {
    const auto config =
        miniredis::server::LoadServerConfig("config/server.conf");

    EXPECT_EQ(config.port, 6379);
    EXPECT_EQ(config.max_clients, 100);
    EXPECT_EQ(config.worker_threads, 4);
    EXPECT_EQ(config.max_pending_connections, 100);
    EXPECT_EQ(config.expiration_cleanup_interval_ms, 100);
    EXPECT_EQ(config.log_level, miniredis::utils::LogLevel::Info);
    EXPECT_EQ(config.data_directory, std::filesystem::path{"./data"});
    EXPECT_TRUE(config.wal_enabled);
    EXPECT_EQ(config.wal_path,
              std::filesystem::path{"data/appendonly.aof"});
    EXPECT_EQ(config.wal_sync_policy,
              miniredis::storage::WalSyncPolicy::Always);
    EXPECT_EQ(config.wal_max_record_size,
              miniredis::storage::kDefaultMaximumWalRecordSize);
    EXPECT_TRUE(config.snapshot_enabled);
    EXPECT_EQ(config.snapshot_path, std::filesystem::path{"data/dump.rdb"});
    EXPECT_EQ(config.snapshot_interval_seconds, 300);
    EXPECT_TRUE(config.snapshot_on_shutdown);
    EXPECT_EQ(config.memtable_max_size_mb, 64);
    EXPECT_EQ(config.max_immutable_memtables, 2);
    EXPECT_EQ(config.sstable_directory,
              std::filesystem::path{"data/sstables"});
    EXPECT_EQ(config.sstable_block_size_kb, 4);
    EXPECT_TRUE(config.sstable_checksum_enabled);
}

TEST(LoggerTest, CanBeInitializedAtConfiguredLogLevel) {
    miniredis::utils::Logger logger;

    EXPECT_FALSE(logger.IsInitialized());
    logger.Initialize(miniredis::utils::LogLevel::Info);
    EXPECT_TRUE(logger.IsInitialized());
}

TEST(ProjectInitializationTest, DefaultConfigurationCanInitializeLogger) {
    const miniredis::server::ServerConfig config{};
    miniredis::utils::Logger logger;

    logger.Initialize(config.log_level);
    EXPECT_TRUE(logger.IsInitialized());
}
