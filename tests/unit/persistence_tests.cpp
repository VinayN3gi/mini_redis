#include "database/command_executor.h"
#include "database/database.h"
#include "storage/snapshot.h"
#include "storage/wal.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <exception>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace {

class TemporaryDirectory {
public:
    TemporaryDirectory() {
        static std::atomic_uint64_t sequence{0};
        const auto stamp = std::chrono::steady_clock::now()
                               .time_since_epoch()
                               .count();
        path_ = std::filesystem::temp_directory_path() /
                ("miniredis-persistence-test-" + std::to_string(stamp) + "-" +
                 std::to_string(sequence.fetch_add(1)));
        std::filesystem::create_directories(path_);
    }

    ~TemporaryDirectory() {
        std::error_code error;
        std::filesystem::remove_all(path_, error);
    }

    std::filesystem::path WalPath() const {
        return path_ / "appendonly.aof";
    }

    const std::filesystem::path& Path() const noexcept {
        return path_;
    }

private:
    std::filesystem::path path_;
};

std::unique_ptr<miniredis::storage::WriteAheadLog> MakeWal(
    const std::filesystem::path& path) {
    return std::make_unique<miniredis::storage::WriteAheadLog>(
        path, miniredis::storage::WalSyncPolicy::Always, 1024 * 1024);
}

std::unique_ptr<miniredis::storage::SnapshotStore> MakeSnapshots(
    const std::filesystem::path& path) {
    return std::make_unique<miniredis::storage::SnapshotStore>(path);
}

miniredis::storage::StorageEngineOptions MakeStorage(
    const std::filesystem::path& directory,
    std::size_t memtable_max_bytes = 1) {
    miniredis::storage::StorageEngineOptions options;
    options.sstable_directory = directory;
    options.memtable_max_bytes = memtable_max_bytes;
    options.max_immutable_memtables = 2;
    options.maximum_record_size = 1024 * 1024;
    options.compaction_enabled = false;
    options.compaction_interval = std::chrono::seconds{3600};
    return options;
}

TEST(DatabasePersistenceTest, RecoversSetOverwriteDeleteAndFlushOperations) {
    TemporaryDirectory directory;
    {
        miniredis::database::Database database(
            std::chrono::milliseconds{5}, MakeWal(directory.WalPath()));
        database.Set("name", "first");
        database.Set("name", "latest");
        database.Set("deleted", "value");
        ASSERT_TRUE(database.Delete("deleted"));
        database.Set("cleared", "value");
        database.Clear();
        database.Set("name", "latest");
        database.Set("after-flush", "survives");
        database.Shutdown();
    }

    miniredis::database::Database recovered(
        std::chrono::milliseconds{5}, MakeWal(directory.WalPath()));
    EXPECT_EQ(recovered.Get("name"), std::optional<std::string>{"latest"});
    EXPECT_FALSE(recovered.Get("deleted").has_value());
    EXPECT_FALSE(recovered.Get("cleared").has_value());
    EXPECT_EQ(recovered.Get("after-flush"),
              std::optional<std::string>{"survives"});
    ASSERT_TRUE(recovered.RecoveryStats().has_value());
    EXPECT_GE(recovered.RecoveryStats()->set_operations, 6);
    EXPECT_EQ(recovered.RecoveryStats()->delete_operations, 1);
    EXPECT_EQ(recovered.RecoveryStats()->flushdb_operations, 1);
    recovered.Shutdown();
}

TEST(DatabasePersistenceTest, PreservesTtlAndExpirationAcrossRestart) {
    using namespace std::chrono_literals;
    TemporaryDirectory directory;
    {
        miniredis::database::Database database(
            5ms, MakeWal(directory.WalPath()));
        miniredis::database::CommandExecutor executor(database);
        const auto temporary_set =
            executor.Execute({"SET", "temporary", "value", "PX", "150"});
        const auto persistent_set =
            executor.Execute({"SET", "persistent", "value", "EX", "5"});
        const auto retained_set =
            executor.Execute({"SET", "retained", "value", "PX", "5000"});
        ASSERT_EQ(std::get<miniredis::protocol::RespSimpleString>(
                      temporary_set.data)
                      .value,
                  "OK");
        ASSERT_EQ(std::get<miniredis::protocol::RespSimpleString>(
                      persistent_set.data)
                      .value,
                  "OK");
        ASSERT_EQ(std::get<miniredis::protocol::RespSimpleString>(
                      retained_set.data)
                      .value,
                  "OK");
        ASSERT_TRUE(database.Persist("persistent"));
        const auto expiring_set =
            executor.Execute({"SET", "cleared-ttl", "temporary", "EX", "5"});
        ASSERT_EQ(std::get<miniredis::protocol::RespSimpleString>(
                      expiring_set.data)
                      .value,
                  "OK");
        database.Set("cleared-ttl", "permanent");
        database.Shutdown();
    }

    std::this_thread::sleep_for(200ms);
    miniredis::database::Database recovered(
        5ms, MakeWal(directory.WalPath()));
    EXPECT_FALSE(recovered.Get("temporary").has_value());
    EXPECT_EQ(recovered.TtlMilliseconds("persistent"), -1);
    EXPECT_EQ(recovered.Get("persistent"),
              std::optional<std::string>{"value"});
    EXPECT_GT(recovered.TtlMilliseconds("retained"), 0);
    EXPECT_LE(recovered.TtlMilliseconds("retained"), 5000);
    EXPECT_EQ(recovered.Get("retained"),
              std::optional<std::string>{"value"});
    EXPECT_EQ(recovered.TtlMilliseconds("cleared-ttl"), -1);
    EXPECT_EQ(recovered.Get("cleared-ttl"),
              std::optional<std::string>{"permanent"});
    recovered.Shutdown();
}

TEST(DatabasePersistenceTest, ReplaysExpireAndPersistAsLatestState) {
    using namespace std::chrono_literals;
    TemporaryDirectory directory;
    {
        miniredis::database::Database database(
            5ms, MakeWal(directory.WalPath()));
        database.Set("key", "value");
        ASSERT_TRUE(database.Expire("key", 30s).value());
        ASSERT_TRUE(database.Persist("key"));
        database.Shutdown();
    }

    miniredis::database::Database recovered(
        5ms, MakeWal(directory.WalPath()));
    EXPECT_EQ(recovered.Get("key"), std::optional<std::string>{"value"});
    EXPECT_EQ(recovered.TtlMilliseconds("key"), -1);
    recovered.Shutdown();
}

TEST(DatabasePersistenceTest, ConcurrentWritesReplayToAcknowledgedFinalState) {
    TemporaryDirectory directory;
    miniredis::database::Database database(
        std::chrono::milliseconds{5}, MakeWal(directory.WalPath()));
    constexpr int kWriterCount = 8;
    constexpr int kWritesPerWriter = 100;
    std::vector<std::thread> writers;
    for (int writer = 0; writer < kWriterCount; ++writer) {
        writers.emplace_back([writer, &database] {
            for (int sequence = 0; sequence < kWritesPerWriter; ++sequence) {
                database.Set("shared",
                             std::to_string(writer) + ":" +
                                 std::to_string(sequence));
            }
        });
    }
    for (std::thread& writer : writers) {
        writer.join();
    }
    const auto acknowledged_value = database.Get("shared");
    ASSERT_TRUE(acknowledged_value.has_value());
    database.Shutdown();

    miniredis::database::Database recovered(
        std::chrono::milliseconds{5}, MakeWal(directory.WalPath()));
    EXPECT_EQ(recovered.Get("shared"), acknowledged_value);
    recovered.Shutdown();
}

TEST(DatabasePersistenceTest, ReportsWalFailureAndDoesNotMutateMemory) {
    TemporaryDirectory directory;
    miniredis::database::Database database(
        std::chrono::milliseconds{5}, MakeWal(directory.WalPath()));
    database.Shutdown();
    miniredis::database::CommandExecutor executor(database);

    const auto result = executor.Execute({"SET", "key", "value"});

    ASSERT_TRUE(std::holds_alternative<miniredis::protocol::RespError>(
        result.data));
    EXPECT_EQ(std::get<miniredis::protocol::RespError>(result.data).message,
              "MISCONF MiniRedis is unable to persist writes to the WAL");
    EXPECT_FALSE(database.Get("key").has_value());
}

TEST(DatabasePersistenceTest, DropsRecordsForSetTtlThatExpiredBeforeRecovery) {
    using namespace std::chrono_literals;
    TemporaryDirectory directory;
    {
        miniredis::database::Database database(
            5ms, MakeWal(directory.WalPath()));
        ASSERT_TRUE(database.Set("expired", "value", 80ms));
        database.Shutdown();
    }
    std::this_thread::sleep_for(120ms);

    miniredis::database::Database recovered(
        5ms, MakeWal(directory.WalPath()));
    EXPECT_FALSE(recovered.Exists("expired"));
    EXPECT_EQ(recovered.TtlMilliseconds("expired"), -2);
    recovered.Shutdown();
}

TEST(DatabasePersistenceTest, ReplaysWritesAfterSnapshotSequence) {
    using namespace std::chrono_literals;
    TemporaryDirectory directory;
    const auto wal_path = directory.WalPath();
    const auto snapshot_path = directory.Path() / "dump.rdb";
    {
        miniredis::database::Database database(
            5ms, MakeWal(wal_path), MakeSnapshots(snapshot_path));
        database.Set("before", "snapshot");
        database.SaveSnapshot();
        database.Set("after", "snapshot");
        database.Shutdown();
    }

    miniredis::database::Database recovered(
        5ms, MakeWal(wal_path), MakeSnapshots(snapshot_path));
    EXPECT_EQ(recovered.Get("before"),
              std::optional<std::string>{"snapshot"});
    EXPECT_EQ(recovered.Get("after"),
              std::optional<std::string>{"snapshot"});
    ASSERT_TRUE(recovered.RecoveryStats().has_value());
    EXPECT_EQ(recovered.RecoveryStats()->records_skipped, 1);
    EXPECT_EQ(recovered.RecoveryStats()->records_replayed, 1);
    recovered.Shutdown();
}

TEST(DatabasePersistenceTest, ReplaysFlushDatabaseAfterSnapshot) {
    using namespace std::chrono_literals;
    TemporaryDirectory directory;
    const auto wal_path = directory.WalPath();
    const auto snapshot_path = directory.Path() / "dump.rdb";
    {
        miniredis::database::Database database(
            5ms, MakeWal(wal_path), MakeSnapshots(snapshot_path));
        database.Set("before", "snapshot");
        database.SaveSnapshot();
        database.Clear();
        database.Set("after", "flush");
        database.Shutdown();
    }

    miniredis::database::Database recovered(
        5ms, MakeWal(wal_path), MakeSnapshots(snapshot_path));
    EXPECT_FALSE(recovered.Get("before").has_value());
    EXPECT_EQ(recovered.Get("after"), std::optional<std::string>{"flush"});
    recovered.Shutdown();
}

TEST(DatabasePersistenceTest, FallsBackToBackupAndReplaysPrunedWalTail) {
    using namespace std::chrono_literals;
    TemporaryDirectory directory;
    const auto wal_path = directory.WalPath();
    const auto snapshot_path = directory.Path() / "dump.rdb";
    {
        miniredis::database::Database database(
            5ms, MakeWal(wal_path), MakeSnapshots(snapshot_path));
        database.Set("key", "initial");
        database.SaveSnapshot();
        database.Set("key", "updated");
        ASSERT_TRUE(database.Delete("key"));
        database.Set("survives", "wal-tail");
        database.SaveSnapshot();
        database.Set("after-snapshot", "tail");
        database.Shutdown();
    }
    {
        std::fstream file(snapshot_path,
                          std::ios::binary | std::ios::in | std::ios::out);
        ASSERT_TRUE(file);
        file.seekg(-1, std::ios::end);
        char byte = 0;
        file.read(&byte, 1);
        ASSERT_TRUE(file);
        file.seekp(-1, std::ios::end);
        byte = static_cast<char>(byte ^ 0x40);
        file.write(&byte, 1);
        ASSERT_TRUE(file);
    }

    miniredis::database::Database recovered(
        5ms, MakeWal(wal_path), MakeSnapshots(snapshot_path));
    EXPECT_TRUE(recovered.SnapshotRecovery().invalid_primary);
    EXPECT_TRUE(recovered.SnapshotRecovery().used_backup);
    EXPECT_FALSE(recovered.Get("key").has_value());
    EXPECT_EQ(recovered.Get("survives"),
              std::optional<std::string>{"wal-tail"});
    EXPECT_EQ(recovered.Get("after-snapshot"),
              std::optional<std::string>{"tail"});
    recovered.Shutdown();
}

TEST(DatabasePersistenceTest, SnapshotPreservesTtlAndOmitsExpiredKeys) {
    using namespace std::chrono_literals;
    TemporaryDirectory directory;
    const auto wal_path = directory.WalPath();
    const auto snapshot_path = directory.Path() / "dump.rdb";
    {
        miniredis::database::Database database(
            5ms, MakeWal(wal_path), MakeSnapshots(snapshot_path));
        ASSERT_TRUE(database.Set("retained", "value", 3s));
        ASSERT_TRUE(database.Set("expired", "value", 70ms));
        database.SaveSnapshot();
        database.Shutdown();
    }
    std::this_thread::sleep_for(120ms);

    miniredis::database::Database recovered(
        5ms, MakeWal(wal_path), MakeSnapshots(snapshot_path));
    EXPECT_GT(recovered.TtlMilliseconds("retained"), 0);
    EXPECT_LE(recovered.TtlMilliseconds("retained"), 3000);
    EXPECT_FALSE(recovered.Get("expired").has_value());
    recovered.Shutdown();
}

TEST(DatabasePersistenceTest, RefusesEmptyWalWhenOnlySnapshotIsCorrupted) {
    using namespace std::chrono_literals;
    TemporaryDirectory directory;
    const auto snapshot_path = directory.Path() / "dump.rdb";
    miniredis::storage::SnapshotStore snapshots(snapshot_path);
    static_cast<void>(snapshots.Write({}, 0));
    {
        std::fstream file(snapshot_path,
                          std::ios::binary | std::ios::in | std::ios::out);
        ASSERT_TRUE(file);
        file.seekg(-1, std::ios::end);
        char byte = 0;
        file.read(&byte, 1);
        ASSERT_TRUE(file);
        file.seekp(-1, std::ios::end);
        file.put(static_cast<char>(byte ^ 0x40));
        ASSERT_TRUE(file);
    }

    EXPECT_THROW(
        miniredis::database::Database(
            5ms, MakeWal(directory.WalPath()), MakeSnapshots(snapshot_path)),
        miniredis::storage::SnapshotError);
    EXPECT_TRUE(std::filesystem::exists(snapshot_path));
}

TEST(DatabasePersistenceTest, RecoversFromFullWalWhenSnapshotIsCorrupted) {
    using namespace std::chrono_literals;
    TemporaryDirectory directory;
    const auto wal_path = directory.WalPath();
    const auto snapshot_path = directory.Path() / "dump.rdb";
    {
        miniredis::database::Database database(
            5ms, MakeWal(wal_path), MakeSnapshots(snapshot_path));
        database.Set("wal-recovery", "safe");
        database.SaveSnapshot();
        database.Shutdown();
    }
    {
        std::fstream file(snapshot_path,
                          std::ios::binary | std::ios::in | std::ios::out);
        ASSERT_TRUE(file);
        file.seekg(-1, std::ios::end);
        char byte = 0;
        file.read(&byte, 1);
        ASSERT_TRUE(file);
        file.seekp(-1, std::ios::end);
        file.put(static_cast<char>(byte ^ 0x40));
        ASSERT_TRUE(file);
    }

    miniredis::database::Database recovered(
        5ms, MakeWal(wal_path), MakeSnapshots(snapshot_path));
    EXPECT_TRUE(recovered.SnapshotRecovery().invalid_primary);
    EXPECT_FALSE(recovered.SnapshotRecovery().metadata.has_value());
    EXPECT_EQ(recovered.Get("wal-recovery"),
              std::optional<std::string>{"safe"});
    recovered.Shutdown();
}

TEST(DatabasePersistenceTest, ConcurrentWritesRemainConsistentDuringSnapshot) {
    using namespace std::chrono_literals;
    TemporaryDirectory directory;
    const auto wal_path = directory.WalPath();
    const auto snapshot_path = directory.Path() / "dump.rdb";
    miniredis::database::Database database(
        5ms, MakeWal(wal_path), MakeSnapshots(snapshot_path));
    for (int index = 0; index < 250; ++index) {
        database.Set("key-" + std::to_string(index), "initial");
    }

    std::exception_ptr snapshot_error;
    std::thread snapshot([&database, &snapshot_error] {
        try {
            database.SaveSnapshot();
        } catch (...) {
            snapshot_error = std::current_exception();
        }
    });
    std::thread writer([&database] {
        for (int index = 0; index < 250; ++index) {
            database.Set("key-" + std::to_string(index), "updated");
        }
    });
    snapshot.join();
    writer.join();
    ASSERT_FALSE(snapshot_error);
    database.Shutdown();

    miniredis::database::Database recovered(
        5ms, MakeWal(wal_path), MakeSnapshots(snapshot_path));
    for (int index = 0; index < 250; ++index) {
        EXPECT_EQ(recovered.Get("key-" + std::to_string(index)),
                  std::optional<std::string>{"updated"});
    }
    recovered.Shutdown();
}

TEST(DatabasePersistenceTest, PeriodicSnapshotWorkerCreatesAndStopsCleanly) {
    using namespace std::chrono_literals;
    TemporaryDirectory directory;
    const auto snapshot_path = directory.Path() / "dump.rdb";
    miniredis::database::Database database(
        5ms, nullptr, MakeSnapshots(snapshot_path), true, 1s, false);
    database.Set("key", "value");

    const auto deadline = std::chrono::steady_clock::now() + 3s;
    while (!std::filesystem::exists(snapshot_path) &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(10ms);
    }
    EXPECT_TRUE(std::filesystem::exists(snapshot_path));
    EXPECT_NO_THROW(database.Shutdown());
}

TEST(DatabasePersistenceTest, RecoversFlushedSstablesAndNewerWalRecords) {
    using namespace std::chrono_literals;
    TemporaryDirectory directory;
    const auto wal_path = directory.WalPath();
    const auto sstable_directory = directory.Path() / "sstables";
    {
        miniredis::database::Database database(
            5ms, MakeWal(wal_path), nullptr, false, 300s, false, {},
            MakeStorage(sstable_directory));
        database.Set("flushed", "old");
        database.Set("flushed", "new");
        database.Set("removed", "value");
        ASSERT_TRUE(database.Delete("removed"));
        database.Set("tail", "wal");
        database.Shutdown();
    }

    miniredis::database::Database recovered(
        5ms, MakeWal(wal_path), nullptr, false, 300s, false, {},
        MakeStorage(sstable_directory));
    EXPECT_EQ(recovered.Get("flushed"), std::optional<std::string>{"new"});
    EXPECT_FALSE(recovered.Get("removed").has_value());
    EXPECT_EQ(recovered.Get("tail"), std::optional<std::string>{"wal"});
    ASSERT_TRUE(recovered.RecoveryStats().has_value());
    EXPECT_GE(recovered.RecoveryStats()->records_skipped, 4);
    recovered.Shutdown();
}

TEST(DatabasePersistenceTest, FlushDatabaseHidesKeysInExistingSstables) {
    using namespace std::chrono_literals;
    TemporaryDirectory directory;
    const auto wal_path = directory.WalPath();
    const auto sstable_directory = directory.Path() / "sstables";
    {
        miniredis::database::Database database(
            5ms, MakeWal(wal_path), nullptr, false, 300s, false, {},
            MakeStorage(sstable_directory));
        database.Set("old", "value");
        database.Set("another", "value");
        database.Clear();
        database.Set("new", "value");
        database.Shutdown();
    }

    miniredis::database::Database recovered(
        5ms, MakeWal(wal_path), nullptr, false, 300s, false, {},
        MakeStorage(sstable_directory));
    EXPECT_FALSE(recovered.Get("old").has_value());
    EXPECT_FALSE(recovered.Get("another").has_value());
    EXPECT_EQ(recovered.Get("new"), std::optional<std::string>{"value"});
    recovered.Shutdown();
}

TEST(DatabasePersistenceTest, PreservesTtlWhenValueIsFlushedToSstable) {
    using namespace std::chrono_literals;
    TemporaryDirectory directory;
    const auto wal_path = directory.WalPath();
    const auto sstable_directory = directory.Path() / "sstables";
    {
        miniredis::database::Database database(
            5ms, MakeWal(wal_path), nullptr, false, 300s, false, {},
            MakeStorage(sstable_directory));
        ASSERT_TRUE(database.Set("ttl", "value", 3s));
        database.Shutdown();
    }

    miniredis::database::Database recovered(
        5ms, MakeWal(wal_path), nullptr, false, 300s, false, {},
        MakeStorage(sstable_directory));
    EXPECT_GT(recovered.TtlMilliseconds("ttl"), 0);
    EXPECT_LE(recovered.TtlMilliseconds("ttl"), 3000);
    EXPECT_EQ(recovered.Get("ttl"), std::optional<std::string>{"value"});
    recovered.Shutdown();
}

TEST(DatabasePersistenceTest, RecoversConcurrentWritesAcrossMemtableFlushes) {
    using namespace std::chrono_literals;
    TemporaryDirectory directory;
    const auto wal_path = directory.WalPath();
    const auto sstable_directory = directory.Path() / "sstables";
    constexpr int kWriters = 4;
    constexpr int kWritesPerWriter = 25;
    {
        miniredis::database::Database database(
            5ms, MakeWal(wal_path), nullptr, false, 300s, false, {},
            MakeStorage(sstable_directory));
        std::vector<std::thread> writers;
        for (int writer = 0; writer < kWriters; ++writer) {
            writers.emplace_back([writer, &database] {
                for (int index = 0; index < kWritesPerWriter; ++index) {
                    database.Set(std::to_string(writer) + ":" +
                                     std::to_string(index),
                                 "value");
                }
            });
        }
        for (auto& writer : writers) {
            writer.join();
        }
        database.Shutdown();
    }

    miniredis::database::Database recovered(
        5ms, MakeWal(wal_path), nullptr, false, 300s, false, {},
        MakeStorage(sstable_directory));
    EXPECT_EQ(recovered.Size(),
              static_cast<std::size_t>(kWriters * kWritesPerWriter));
    for (int writer = 0; writer < kWriters; ++writer) {
        for (int index = 0; index < kWritesPerWriter; ++index) {
            EXPECT_EQ(recovered.Get(std::to_string(writer) + ":" +
                                    std::to_string(index)),
                      std::optional<std::string>{"value"});
        }
    }
    recovered.Shutdown();
}

TEST(DatabasePersistenceTest, RecoversAfterManualCompactionAndWalCoverage) {
    using namespace std::chrono_literals;
    TemporaryDirectory directory;
    const auto wal_path = directory.WalPath();
    const auto sstable_directory = directory.Path() / "sstables";
    {
        auto options = MakeStorage(sstable_directory);
        options.level0_file_threshold = 2;
        miniredis::database::Database database(
            5ms, MakeWal(wal_path), nullptr, false, 300s, false, {},
            options);
        database.Set("key", "old");
        database.Set("other", "value");
        database.Set("key", "new");
        ASSERT_TRUE(database.Delete("other"));
        database.Set("filler", "value");

        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds{5};
        while (database.StorageStatistics().sstable_count_by_level[0] < 4 &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(5ms);
        }
        ASSERT_GE(database.StorageStatistics().sstable_count_by_level[0], 4);
        ASSERT_TRUE(database.CompactStorageNow());
        EXPECT_EQ(database.Get("key"), std::optional<std::string>{"new"});
        EXPECT_FALSE(database.Get("other").has_value());
        database.Shutdown();
    }

    auto options = MakeStorage(sstable_directory);
    options.level0_file_threshold = 2;
    miniredis::database::Database recovered(
        5ms, MakeWal(wal_path), nullptr, false, 300s, false, {}, options);
    EXPECT_EQ(recovered.Get("key"), std::optional<std::string>{"new"});
    EXPECT_FALSE(recovered.Get("other").has_value());
    EXPECT_EQ(recovered.StorageStatistics().sstable_count_by_level[1], 1);
    ASSERT_TRUE(recovered.RecoveryStats().has_value());
    EXPECT_GE(recovered.RecoveryStats()->records_skipped, 4);
    recovered.Shutdown();
}

TEST(DatabasePersistenceTest, CompactionRetainsTombstoneNeededBySnapshotRecovery) {
    using namespace std::chrono_literals;
    TemporaryDirectory directory;
    const auto wal_path = directory.WalPath();
    const auto snapshot_path = directory.Path() / "dump.rdb";
    const auto sstable_directory = directory.Path() / "sstables";
    auto options = MakeStorage(sstable_directory);
    options.level0_file_threshold = 2;
    {
        miniredis::database::Database database(
            5ms, MakeWal(wal_path),
            std::make_unique<miniredis::storage::SnapshotStore>(snapshot_path),
            false, 300s, false, {}, options);
        database.Set("key", "before-snapshot");
        database.SaveSnapshot();
        ASSERT_TRUE(database.Delete("key"));
        database.Set("filler-1", "value");
        database.Set("filler-2", "value");
        database.Set("filler-3", "value");

        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds{5};
        while (database.StorageStatistics().sstable_count_by_level[0] < 4 &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(5ms);
        }
        ASSERT_GE(database.StorageStatistics().sstable_count_by_level[0], 4);
        ASSERT_TRUE(database.CompactStorageNow());
        EXPECT_EQ(database.StorageStatistics().tombstones_retained, 1);
        EXPECT_EQ(database.StorageStatistics().tombstones_removed, 0);
        EXPECT_FALSE(database.Get("key").has_value());
        database.Shutdown();
    }

    miniredis::database::Database recovered(
        5ms, MakeWal(wal_path),
        std::make_unique<miniredis::storage::SnapshotStore>(snapshot_path),
        false, 300s, false, {}, options);
    EXPECT_FALSE(recovered.Get("key").has_value());
    EXPECT_EQ(recovered.Get("filler-1"),
              std::optional<std::string>{"value"});
    recovered.Shutdown();
}

}  // namespace
