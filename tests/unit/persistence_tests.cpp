#include "database/command_executor.h"
#include "database/database.h"
#include "storage/wal.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <filesystem>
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

private:
    std::filesystem::path path_;
};

std::unique_ptr<miniredis::storage::WriteAheadLog> MakeWal(
    const std::filesystem::path& path) {
    return std::make_unique<miniredis::storage::WriteAheadLog>(
        path, miniredis::storage::WalSyncPolicy::Always, 1024 * 1024);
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

}  // namespace
