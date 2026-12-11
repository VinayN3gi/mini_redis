#include "storage/immutable_memtable.h"
#include "storage/memtable.h"
#include "storage/sstable.h"
#include "storage/sstable_reader.h"
#include "storage/storage_engine.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <map>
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
                ("miniredis-lsm-test-" + std::to_string(stamp) + "-" +
                 std::to_string(sequence.fetch_add(1)));
        std::filesystem::create_directories(path_);
    }

    ~TemporaryDirectory() {
        std::error_code error;
        std::filesystem::remove_all(path_, error);
    }

    const std::filesystem::path& Path() const noexcept {
        return path_;
    }

private:
    std::filesystem::path path_;
};

using miniredis::storage::StorageRecord;

TEST(MemtableTest, StoresSortedVersionsAndTtlMetadata) {
    miniredis::storage::Memtable memtable;
    memtable.Put(StorageRecord{"z", "last", 3, 9000, false, false});
    memtable.Put(StorageRecord{"a", "first", 1, std::nullopt, false, false});
    memtable.Put(StorageRecord{"z", "latest", 4, std::nullopt, false, false});
    memtable.Put(StorageRecord{"z", "stale", 2, std::nullopt, false, false});

    const auto records = memtable.Records();

    ASSERT_EQ(records.size(), 2);
    EXPECT_EQ(records[0].key, "a");
    EXPECT_EQ(records[1].key, "z");
    EXPECT_EQ(records[1].value, "latest");
    EXPECT_EQ(records[1].sequence, 4);
    EXPECT_FALSE(records[1].expiration_unix_ms.has_value());
    EXPECT_GT(memtable.ApproximateMemoryUsage(), 0);
}

TEST(MemtableTest, RetainsTombstonesAndSupportsConcurrentAccess) {
    miniredis::storage::Memtable memtable;
    memtable.Put(StorageRecord{"removed", {}, 5, std::nullopt, true, false});
    ASSERT_TRUE(memtable.Get("removed")->tombstone);

    constexpr int kThreads = 4;
    constexpr int kEntriesPerThread = 100;
    std::vector<std::thread> writers;
    for (int writer = 0; writer < kThreads; ++writer) {
        writers.emplace_back([writer, &memtable] {
            for (int index = 0; index < kEntriesPerThread; ++index) {
                const std::string key =
                    std::to_string(writer) + ":" + std::to_string(index);
                memtable.Put(StorageRecord{key, "value", 6,
                                           std::nullopt, false, false});
                EXPECT_TRUE(memtable.Get(key).has_value());
            }
        });
    }
    for (auto& writer : writers) {
        writer.join();
    }

    EXPECT_EQ(memtable.Records().size(),
              static_cast<std::size_t>(kThreads * kEntriesPerThread + 1));
}

TEST(ImmutableMemtableTest, FrozenRecordsRemainReadOnlyAndSorted) {
    std::map<std::string, StorageRecord, std::less<>> records;
    records.emplace("b", StorageRecord{"b", "two", 2, std::nullopt, false});
    records.emplace("a", StorageRecord{"a", "one", 1, 9000, false});
    miniredis::storage::ImmutableMemtable immutable(std::move(records), 2);

    const auto frozen = immutable.Records();

    ASSERT_EQ(frozen.size(), 2);
    EXPECT_EQ(frozen[0].key, "a");
    EXPECT_EQ(immutable.Get("b")->value, "two");
    EXPECT_EQ(immutable.CoveredSequence(), 2);
    EXPECT_FALSE(immutable.Empty());
    EXPECT_GT(immutable.ApproximateMemoryUsage(), 0);
}

TEST(SSTableTest, WritesAndReadsSortedBinarySafeRecords) {
    TemporaryDirectory directory;
    const auto path = directory.Path() / "table-1.sst";
    const std::string binary_value{"a\0b\xff", 4};
    const std::vector<StorageRecord> records{
        {"", "", 1, std::nullopt, false, false},
        {"binary", binary_value, 2, 4102444800000, false, false},
        {"deleted", {}, 3, std::nullopt, true, false}};
    const auto metadata = miniredis::storage::SSTable::Write(
        path, 1, records, true, 1024);
    miniredis::storage::SSTableReader reader(path, 1024);

    EXPECT_EQ(metadata.minimum_sequence, 1);
    EXPECT_EQ(metadata.maximum_sequence, 3);
    EXPECT_EQ(reader.Get("")->value, "");
    EXPECT_EQ(reader.Get("binary")->value, binary_value);
    EXPECT_EQ(reader.Get("binary")->expiration_unix_ms, 4102444800000);
    EXPECT_TRUE(reader.Get("deleted")->tombstone);
    EXPECT_FALSE(reader.Get("missing").has_value());
    EXPECT_EQ(reader.Keys().size(), 3);
}

TEST(SSTableTest, DetectsChecksumCorruptionAndTruncation) {
    TemporaryDirectory directory;
    const auto path = directory.Path() / "table-1.sst";
    static_cast<void>(miniredis::storage::SSTable::Write(
        path, 1, {{"key", "value", 1, std::nullopt, false, false}}, true,
        1024));
    {
        std::fstream file(path, std::ios::binary | std::ios::in | std::ios::out);
        ASSERT_TRUE(file);
        file.seekp(-1, std::ios::end);
        char checksum_byte = 0;
        file.seekg(-1, std::ios::end);
        file.get(checksum_byte);
        file.seekp(-1, std::ios::end);
        file.put(static_cast<char>(checksum_byte ^ 0x01));
    }
    EXPECT_THROW(miniredis::storage::SSTableReader(path, 1024),
                 miniredis::storage::StorageError);

    std::filesystem::resize_file(path, 50);
    EXPECT_THROW(miniredis::storage::SSTableReader(path, 1024),
                 miniredis::storage::StorageError);
}

TEST(SSTableTest, RejectsUnsupportedFormatVersion) {
    TemporaryDirectory directory;
    const auto path = directory.Path() / "table-1.sst";
    static_cast<void>(miniredis::storage::SSTable::Write(
        path, 1, {{"key", "value", 1, std::nullopt, false, false}}, true,
        1024));
    {
        std::fstream file(path, std::ios::binary | std::ios::in | std::ios::out);
        ASSERT_TRUE(file);
        file.seekp(4);
        file.put(2);
    }

    EXPECT_THROW(miniredis::storage::SSTableReader(path, 1024),
                 miniredis::storage::StorageError);
}

TEST(SSTableTest, RejectsOversizedAndMalformedRecordLengths) {
    TemporaryDirectory directory;
    const auto path = directory.Path() / "table-1.sst";
    static_cast<void>(miniredis::storage::SSTable::Write(
        path, 1, {{"key", "value", 1, std::nullopt, false, false}}, true,
        1024));
    {
        std::fstream file(path, std::ios::binary | std::ios::in | std::ios::out);
        ASSERT_TRUE(file);
        file.seekp(48);
        file.put(static_cast<char>(0xff));
        file.put(static_cast<char>(0xff));
        file.put(static_cast<char>(0xff));
        file.put(static_cast<char>(0x7f));
    }

    EXPECT_THROW(miniredis::storage::SSTableReader(path, 1024),
                 miniredis::storage::StorageError);
}

TEST(StorageEngineTest, FlushesToManifestAndRecoversNewestTombstone) {
    TemporaryDirectory directory;
    miniredis::storage::StorageEngineOptions options;
    options.sstable_directory = directory.Path();
    options.memtable_max_bytes = 1;
    options.max_immutable_memtables = 2;
    options.maximum_record_size = 1024;
    {
        miniredis::storage::StorageEngine engine(options);
        engine.Apply(StorageRecord{"key", "old", 1, std::nullopt, false});
        engine.Apply(StorageRecord{"key", "new", 2, std::nullopt, false});
        engine.Apply(
            StorageRecord{"key", {}, 3, std::nullopt, true, false});
        engine.Apply(StorageRecord{"other", "value", 4, std::nullopt, false});
        engine.Apply(StorageRecord{"filler", "value", 5, std::nullopt, false});

        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::seconds{3};
        while (engine.ManifestSequence() < 4 &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds{5});
        }
        EXPECT_FALSE(engine.Get("key").has_value());
        ASSERT_TRUE(engine.Get("other").has_value());
        EXPECT_EQ(engine.Get("other")->value, "value");
        EXPECT_NO_THROW(engine.Shutdown());
    }

    miniredis::storage::StorageEngine recovered(options);
    EXPECT_FALSE(recovered.Get("key").has_value());
    ASSERT_TRUE(recovered.Get("other").has_value());
    EXPECT_EQ(recovered.Get("other")->value, "value");
    EXPECT_GE(recovered.ManifestSequence(), 4);
    EXPECT_GT(recovered.SSTableCount(), 0);
    recovered.Shutdown();
}

}  // namespace
