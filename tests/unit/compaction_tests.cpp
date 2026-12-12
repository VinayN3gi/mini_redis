#include "storage/compaction.h"
#include "storage/compaction_strategy.h"
#include "storage/sstable.h"
#include "storage/storage_engine.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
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
                ("miniredis-compaction-test-" + std::to_string(stamp) + "-" +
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

using miniredis::storage::CompactionTableInfo;
using miniredis::storage::StorageRecord;

void AppendU16(std::vector<unsigned char>& bytes, std::uint16_t value) {
    bytes.push_back(static_cast<unsigned char>(value));
    bytes.push_back(static_cast<unsigned char>(value >> 8));
}

void AppendU32(std::vector<unsigned char>& bytes, std::uint32_t value) {
    for (unsigned int shift = 0; shift < 32; shift += 8) {
        bytes.push_back(static_cast<unsigned char>(value >> shift));
    }
}

void AppendU64(std::vector<unsigned char>& bytes, std::uint64_t value) {
    for (unsigned int shift = 0; shift < 64; shift += 8) {
        bytes.push_back(static_cast<unsigned char>(value >> shift));
    }
}

std::uint32_t Crc32(const std::vector<unsigned char>& bytes) {
    std::uint32_t crc = 0xffffffffU;
    for (unsigned char byte : bytes) {
        crc ^= byte;
        for (unsigned int bit = 0; bit < 8; ++bit) {
            const std::uint32_t mask = 0U - (crc & 1U);
            crc = (crc >> 1) ^ (0xedb88320U & mask);
        }
    }
    return ~crc;
}

TEST(LeveledCompactionStrategyTest, SelectsOverlappingTablesWithinInputLimit) {
    const std::vector<CompactionTableInfo> tables{
        {1, 0, "a", "m", 1, 50},
        {2, 0, "h", "z", 2, 50},
        {3, 0, "zz", "zzz", 3, 50},
        {4, 1, "g", "n", 4, 80},
        {5, 1, "y", "zzzz", 5, 80}};
    const miniredis::storage::LeveledCompactionOptions options{
        2, 1024, 4};

    const auto plan =
        miniredis::storage::LeveledCompactionStrategy::Select(tables, options);

    ASSERT_TRUE(plan.has_value());
    EXPECT_EQ(plan->source_level, 0);
    EXPECT_EQ(plan->target_level, 1);
    EXPECT_EQ(plan->input_table_ids,
              (std::vector<std::uint64_t>{1, 2, 4, 5}));
}

TEST(LeveledCompactionStrategyTest, RollsLevelOneIntoLevelTwoAtSizeLimit) {
    const std::vector<CompactionTableInfo> tables{
        {10, 1, "a", "m", 10, 80},
        {11, 1, "n", "z", 11, 80},
        {12, 2, "c", "f", 12, 30}};
    const miniredis::storage::LeveledCompactionOptions options{
        4, 100, 4};

    const auto plan =
        miniredis::storage::LeveledCompactionStrategy::Select(tables, options);

    ASSERT_TRUE(plan.has_value());
    EXPECT_EQ(plan->source_level, 1);
    EXPECT_EQ(plan->target_level, 2);
    EXPECT_EQ(plan->input_table_ids,
              (std::vector<std::uint64_t>{10, 11, 12}));
}

TEST(CompactionMergeTest, ResolvesVersionsAndSafelyCleansTombstonesAndTtl) {
    const std::vector<StorageRecord> records{
        {"deleted", "old", 1, std::nullopt, false, false},
        {"deleted", {}, 4, std::nullopt, true, false},
        {"expired", "old", 2, std::nullopt, false, false},
        {"expired", "stale", 3, 100, false, false},
        {"live", "old", 5, std::nullopt, false, false},
        {"live", "new", 6, 5000, false, false}};
    const auto now_ms = 1000;

    const auto cleaned = miniredis::storage::Compaction::Merge(
        records, [](const StorageRecord&) { return false; }, true, now_ms);

    ASSERT_EQ(cleaned.records.size(), 1);
    EXPECT_EQ(cleaned.records[0].key, "live");
    EXPECT_EQ(cleaned.records[0].value, "new");
    EXPECT_EQ(cleaned.records[0].expiration_unix_ms, 5000);
    EXPECT_EQ(cleaned.tombstones_removed, 1);
    EXPECT_EQ(cleaned.records_processed, 6);
    EXPECT_EQ(cleaned.records_discarded, 5);
}

TEST(CompactionMergeTest, RetainsTombstonesAndExpiredValuesOverOlderData) {
    const std::vector<StorageRecord> records{
        {"deleted", {}, 4, std::nullopt, true, false},
        {"expired", "value", 5, 100, false, false}};

    const auto retained = miniredis::storage::Compaction::Merge(
        records, [](const StorageRecord&) { return true; }, true, 1000);

    ASSERT_EQ(retained.records.size(), 2);
    EXPECT_TRUE(retained.records[0].tombstone);
    EXPECT_TRUE(retained.records[1].expiration_unix_ms.has_value());
    EXPECT_EQ(retained.tombstones_retained, 1);
    EXPECT_EQ(retained.tombstones_removed, 0);
}

miniredis::storage::StorageEngineOptions MakeOptions(
    const std::filesystem::path& directory) {
    miniredis::storage::StorageEngineOptions options;
    options.sstable_directory = directory;
    options.memtable_max_bytes = 1;
    options.max_immutable_memtables = 2;
    options.maximum_record_size = 1024 * 1024;
    options.compaction_enabled = false;
    options.level0_file_threshold = 4;
    options.max_compaction_input_files = 8;
    options.compaction_interval = std::chrono::seconds{3600};
    return options;
}

void WaitForManifestSequence(miniredis::storage::StorageEngine& engine,
                             std::uint64_t sequence) {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds{5};
    while (engine.ManifestSequence() < sequence &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds{5});
    }
}

TEST(StorageEngineCompactionTest, CompactsAndRecoversLatestValuesAndTtl) {
    TemporaryDirectory directory;
    const auto expiration =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            (std::chrono::system_clock::now() + std::chrono::hours{1})
                .time_since_epoch())
            .count();
    {
        auto options = MakeOptions(directory.Path());
        miniredis::storage::StorageEngine engine(options);
        engine.Apply({"key", "old", 1, std::nullopt, false, false});
        engine.Apply({"key", "new", 2, std::nullopt, false, false});
        engine.Apply({"deleted", "value", 3, std::nullopt, false, false});
        engine.Apply({"deleted", {}, 4, std::nullopt, true, false});
        engine.Apply({"expired", "value", 5, 1, false, false});
        engine.Apply({"ttl", "value", 6, expiration, false, false});
        engine.Apply({"filler", "value", 7, std::nullopt, false, false});
        WaitForManifestSequence(engine, 6);

        const auto before = engine.Stats();
        ASSERT_EQ(before.sstable_count_by_level[0], 6);
        ASSERT_TRUE(engine.CompactNow());

        const auto after = engine.Stats();
        EXPECT_EQ(after.sstable_count_by_level[0], 0);
        EXPECT_EQ(after.sstable_count_by_level[1], 1);
        EXPECT_EQ(after.total_sstable_count, 1);
        EXPECT_EQ(after.compaction_jobs_completed, 1);
        EXPECT_EQ(after.records_processed, 6);
        EXPECT_EQ(after.records_discarded, 4);
        EXPECT_EQ(after.tombstones_removed, 1);
        EXPECT_GT(after.bytes_reclaimed, 0);
        ASSERT_TRUE(engine.Get("key").has_value());
        EXPECT_EQ(engine.Get("key")->value, "new");
        EXPECT_FALSE(engine.Get("deleted").has_value());
        EXPECT_FALSE(engine.Get("expired").has_value());
        ASSERT_TRUE(engine.Get("ttl").has_value());
        EXPECT_EQ(engine.Get("ttl")->expiration_unix_ms, expiration);
        engine.Shutdown();
    }

    miniredis::storage::StorageEngine recovered(MakeOptions(directory.Path()));
    EXPECT_FALSE(recovered.Get("deleted").has_value());
    ASSERT_TRUE(recovered.Get("key").has_value());
    EXPECT_EQ(recovered.Get("key")->value, "new");
    EXPECT_EQ(recovered.Get("ttl")->expiration_unix_ms, expiration);
    EXPECT_EQ(recovered.Stats().total_sstable_count, 1);
    recovered.Shutdown();
}

TEST(StorageEngineCompactionTest, KeepsInputsWhenCompactionReadFails) {
    TemporaryDirectory directory;
    auto options = MakeOptions(directory.Path());
    options.level0_file_threshold = 2;
    miniredis::storage::StorageEngine engine(options);
    engine.Apply({"a", "one", 1, std::nullopt, false, false});
    engine.Apply({"b", "two", 2, std::nullopt, false, false});
    WaitForManifestSequence(engine, 2);
    ASSERT_EQ(engine.SSTableCount(), 2);

    const auto first_table = directory.Path() / "table-1.sst";
    {
        std::fstream file(first_table,
                          std::ios::binary | std::ios::in | std::ios::out);
        ASSERT_TRUE(file);
        file.seekp(-1, std::ios::end);
        char byte = 0;
        file.seekg(-1, std::ios::end);
        file.get(byte);
        file.seekp(-1, std::ios::end);
        file.put(static_cast<char>(byte ^ 1));
    }

    EXPECT_FALSE(engine.CompactNow());
    EXPECT_EQ(engine.SSTableCount(), 2);
    EXPECT_TRUE(std::filesystem::exists(first_table));
    EXPECT_EQ(engine.Stats().compaction_failures, 1);
    engine.Shutdown();
}

TEST(StorageEngineCompactionTest, ReadsAndWritesRemainAvailableDuringCompaction) {
    TemporaryDirectory directory;
    auto options = MakeOptions(directory.Path());
    options.level0_file_threshold = 2;
    miniredis::storage::StorageEngine engine(options);
    engine.Apply({"a", "one", 1, std::nullopt, false, false});
    engine.Apply({"b", "two", 2, std::nullopt, false, false});
    engine.Apply({"c", "three", 3, std::nullopt, false, false});
    WaitForManifestSequence(engine, 2);

    std::atomic_bool compacted{false};
    std::thread compactor([&] {
        compacted.store(engine.CompactNow());
    });
    for (int attempt = 0; attempt < 20; ++attempt) {
        const auto value = engine.Get("a");
        ASSERT_TRUE(value.has_value());
        EXPECT_EQ(value->value, "one");
        std::this_thread::yield();
    }
    engine.Apply({"d", "four", 4, std::nullopt, false, false});
    compactor.join();

    EXPECT_TRUE(compacted.load());
    ASSERT_TRUE(engine.Get("d").has_value());
    EXPECT_EQ(engine.Get("d")->value, "four");
    EXPECT_EQ(engine.Get("a")->value, "one");
    engine.Shutdown();
}

TEST(StorageEngineCompactionTest, BackgroundWorkerCompactsAfterFlushThreshold) {
    TemporaryDirectory directory;
    auto options = MakeOptions(directory.Path());
    options.compaction_enabled = true;
    options.compaction_interval = std::chrono::seconds{10};
    options.level0_file_threshold = 2;
    miniredis::storage::StorageEngine engine(options);
    engine.Apply({"a", "one", 1, std::nullopt, false, false});
    engine.Apply({"b", "two", 2, std::nullopt, false, false});
    engine.Apply({"filler", "value", 3, std::nullopt, false, false});

    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds{5};
    while (engine.Stats().sstable_count_by_level[1] == 0 &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds{5});
    }

    EXPECT_EQ(engine.Stats().sstable_count_by_level[1], 1);
    EXPECT_EQ(engine.Stats().compaction_jobs_completed, 1);
    engine.Shutdown();
}

TEST(StorageEngineCompactionTest, PromotesLevelOneTablesIntoLevelTwo) {
    TemporaryDirectory directory;
    auto options = MakeOptions(directory.Path());
    options.level0_file_threshold = 2;
    options.level1_max_size_bytes = 1;
    miniredis::storage::StorageEngine engine(options);
    engine.Apply({"a", "one", 1, std::nullopt, false, false});
    engine.Apply({"z", "two", 2, std::nullopt, false, false});
    engine.Apply({"filler", "value", 3, std::nullopt, false, false});
    WaitForManifestSequence(engine, 2);

    ASSERT_TRUE(engine.CompactNow());
    EXPECT_EQ(engine.Stats().sstable_count_by_level[1], 1);
    ASSERT_TRUE(engine.CompactNow());
    EXPECT_EQ(engine.Stats().sstable_count_by_level[1], 0);
    EXPECT_EQ(engine.Stats().sstable_count_by_level[2], 1);
    EXPECT_EQ(engine.Get("a")->value, "one");
    EXPECT_EQ(engine.Get("z")->value, "two");
    engine.Shutdown();

    miniredis::storage::StorageEngine recovered(MakeOptions(directory.Path()));
    EXPECT_EQ(recovered.Stats().sstable_count_by_level[2], 1);
    EXPECT_EQ(recovered.Get("a")->value, "one");
    recovered.Shutdown();
}

TEST(StorageEngineCompactionTest, CompactionPreservesFlushDatabaseBarrier) {
    TemporaryDirectory directory;
    auto options = MakeOptions(directory.Path());
    options.level0_file_threshold = 2;
    {
        miniredis::storage::StorageEngine engine(options);
        engine.Apply({"a", "one", 1, std::nullopt, false, false});
        engine.Apply({"b", "two", 2, std::nullopt, false, false});
        engine.Apply({"filler", "value", 3, std::nullopt, false, false});
        WaitForManifestSequence(engine, 2);
        engine.ApplyFlush(4);
        EXPECT_FALSE(engine.Get("a").has_value());
        ASSERT_TRUE(engine.CompactNow());
        EXPECT_EQ(engine.ManifestSequence(), 4);
        engine.Shutdown();
    }

    miniredis::storage::StorageEngine recovered(MakeOptions(directory.Path()));
    EXPECT_FALSE(recovered.Get("a").has_value());
    EXPECT_FALSE(recovered.Get("b").has_value());
    EXPECT_EQ(recovered.ManifestSequence(), 4);
    recovered.Shutdown();
}

TEST(StorageEngineCompactionTest, CleansOrphanedFilesOnStartup) {
    TemporaryDirectory directory;
    {
        std::ofstream orphan_table(directory.Path() / "orphan.sst",
                                  std::ios::binary);
        orphan_table << "partial table";
    }
    {
        std::ofstream temporary(directory.Path() / "compaction.tmp",
                                std::ios::binary);
        temporary << "partial output";
    }

    miniredis::storage::StorageEngine engine(MakeOptions(directory.Path()));

    EXPECT_FALSE(std::filesystem::exists(directory.Path() / "orphan.sst"));
    EXPECT_FALSE(std::filesystem::exists(directory.Path() / "compaction.tmp"));
    engine.Shutdown();
}

TEST(StorageEngineCompactionTest, LoadsLegacyManifestAsLevelZero) {
    TemporaryDirectory directory;
    const auto table_path = directory.Path() / "table-1.sst";
    static_cast<void>(miniredis::storage::SSTable::Write(
        table_path, 1, {{"legacy", "value", 1, std::nullopt, false, false}},
        true, 1024));

    std::vector<unsigned char> manifest{'M', 'R', 'M', 'F'};
    AppendU16(manifest, 1);
    AppendU16(manifest, 36);
    AppendU64(manifest, 1);
    AppendU64(manifest, 0);
    AppendU64(manifest, 1);
    AppendU64(manifest, 1);
    AppendU64(manifest, 1);
    AppendU64(manifest, 1);
    AppendU64(manifest, 1);
    const std::string file_name = "table-1.sst";
    AppendU16(manifest, static_cast<std::uint16_t>(file_name.size()));
    manifest.insert(manifest.end(), file_name.begin(), file_name.end());
    AppendU32(manifest, Crc32(manifest));
    {
        std::ofstream file(directory.Path() / "MANIFEST", std::ios::binary);
        ASSERT_TRUE(file);
        file.write(reinterpret_cast<const char*>(manifest.data()),
                   static_cast<std::streamsize>(manifest.size()));
    }

    auto options = MakeOptions(directory.Path());
    miniredis::storage::StorageEngine engine(options);

    ASSERT_TRUE(engine.Get("legacy").has_value());
    EXPECT_EQ(engine.Get("legacy")->value, "value");
    EXPECT_EQ(engine.Stats().sstable_count_by_level[0], 1);
    engine.Shutdown();
}

}  // namespace
