#include "storage/snapshot.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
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
                ("miniredis-snapshot-test-" + std::to_string(stamp) + "-" +
                 std::to_string(sequence.fetch_add(1)));
        std::filesystem::create_directories(path_);
    }

    ~TemporaryDirectory() {
        std::error_code error;
        std::filesystem::remove_all(path_, error);
    }

    std::filesystem::path SnapshotPath() const {
        return path_ / "dump.rdb";
    }

private:
    std::filesystem::path path_;
};

void CorruptLastByte(const std::filesystem::path& path) {
    std::fstream file(path, std::ios::binary | std::ios::in | std::ios::out);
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

TEST(SnapshotStoreTest, WritesAndRestoresBinarySafeRecordsAndTtl) {
    TemporaryDirectory directory;
    miniredis::storage::SnapshotStore snapshots(directory.SnapshotPath());
    const std::string binary_key{"key\0tail", 8};
    const std::string binary_value{"value\0bytes", 11};
    const std::vector<miniredis::storage::SnapshotRecord> expected{
        {binary_key, binary_value, 4102444800000},
        {"persistent", "value", std::nullopt}};

    const auto written = snapshots.Write(expected, 42);
    std::vector<miniredis::storage::SnapshotRecord> restored;
    const auto recovery = snapshots.Load(
        [&restored](const miniredis::storage::SnapshotRecord& record) {
            restored.push_back(record);
        });

    ASSERT_TRUE(recovery.metadata.has_value());
    EXPECT_EQ(recovery.metadata->last_sequence, 42);
    EXPECT_EQ(recovery.metadata->record_count, 2);
    EXPECT_EQ(written.record_count, 2);
    ASSERT_EQ(restored.size(), 2);
    EXPECT_EQ(restored[0].key, binary_key);
    EXPECT_EQ(restored[0].value, binary_value);
    EXPECT_EQ(restored[0].expiration_unix_ms, 4102444800000);
    EXPECT_EQ(restored[1].expiration_unix_ms, std::nullopt);
}

TEST(SnapshotStoreTest, FallsBackToPreviousValidSnapshot) {
    TemporaryDirectory directory;
    miniredis::storage::SnapshotStore snapshots(directory.SnapshotPath());
    static_cast<void>(
        snapshots.Write({{"key", "old", std::nullopt}}, 1));
    static_cast<void>(
        snapshots.Write({{"key", "new", std::nullopt}}, 2));
    CorruptLastByte(directory.SnapshotPath());

    std::vector<miniredis::storage::SnapshotRecord> restored;
    const auto recovery = snapshots.Load(
        [&restored](const miniredis::storage::SnapshotRecord& record) {
            restored.push_back(record);
        });

    EXPECT_TRUE(recovery.invalid_primary);
    EXPECT_TRUE(recovery.used_backup);
    ASSERT_TRUE(recovery.metadata.has_value());
    EXPECT_EQ(recovery.metadata->last_sequence, 1);
    ASSERT_EQ(restored.size(), 1);
    EXPECT_EQ(restored[0].value, "old");
}

TEST(SnapshotStoreTest, RejectsIncompleteSnapshotWithoutPartialReplay) {
    TemporaryDirectory directory;
    miniredis::storage::SnapshotStore snapshots(directory.SnapshotPath());
    static_cast<void>(
        snapshots.Write({{"key", "value", std::nullopt}}, 1));
    std::filesystem::resize_file(directory.SnapshotPath(), 10);
    std::size_t replayed = 0;

    const auto recovery =
        snapshots.Load([&replayed](const auto&) { ++replayed; });

    EXPECT_TRUE(recovery.invalid_primary);
    EXPECT_FALSE(recovery.metadata.has_value());
    EXPECT_EQ(replayed, 0);
}

TEST(SnapshotStoreTest, RejectsUnsupportedSnapshotVersion) {
    TemporaryDirectory directory;
    miniredis::storage::SnapshotStore snapshots(directory.SnapshotPath());
    static_cast<void>(snapshots.Write({}, 0));
    {
        std::fstream file(directory.SnapshotPath(),
                          std::ios::binary | std::ios::in | std::ios::out);
        ASSERT_TRUE(file);
        file.seekp(4);
        file.put(2);
        ASSERT_TRUE(file);
    }

    const auto recovery = snapshots.Load([](const auto&) {});

    EXPECT_TRUE(recovery.invalid_primary);
    EXPECT_FALSE(recovery.metadata.has_value());
}

TEST(SnapshotStoreTest, FailedWriteLeavesPreviousSnapshotIntact) {
    TemporaryDirectory directory;
    miniredis::storage::SnapshotStore snapshots(directory.SnapshotPath(), 24);
    static_cast<void>(snapshots.Write({}, 0));

    EXPECT_THROW(
        static_cast<void>(snapshots.Write(
            {{"key", "value that exceeds the limit", std::nullopt}}, 1)),
        miniredis::storage::SnapshotError);

    std::vector<miniredis::storage::SnapshotRecord> restored;
    const auto recovery = snapshots.Load(
        [&restored](const miniredis::storage::SnapshotRecord& record) {
            restored.push_back(record);
        });
    ASSERT_TRUE(recovery.metadata.has_value());
    EXPECT_EQ(recovery.metadata->last_sequence, 0);
    EXPECT_EQ(recovery.metadata->record_count, 0);
    EXPECT_TRUE(restored.empty());
}

TEST(SnapshotStoreTest, RejectsOversizedRecordBeforeReplayingAnyData) {
    TemporaryDirectory directory;
    miniredis::storage::SnapshotStore snapshots(directory.SnapshotPath());
    static_cast<void>(
        snapshots.Write({{"key", "value", std::nullopt}}, 1));
    {
        std::fstream file(directory.SnapshotPath(),
                          std::ios::binary | std::ios::in | std::ios::out);
        ASSERT_TRUE(file);
        file.seekp(36);
        for (int index = 0; index < 4; ++index) {
            file.put(static_cast<char>(0xff));
        }
        ASSERT_TRUE(file);
    }
    std::size_t replayed = 0;

    const auto recovery =
        snapshots.Load([&replayed](const auto&) { ++replayed; });

    EXPECT_TRUE(recovery.invalid_primary);
    EXPECT_FALSE(recovery.metadata.has_value());
    EXPECT_EQ(replayed, 0);
}

}  // namespace
