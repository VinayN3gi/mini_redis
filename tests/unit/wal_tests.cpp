#include "storage/wal.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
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
                ("miniredis-wal-test-" + std::to_string(stamp) + "-" +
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

using miniredis::storage::WalOperation;
using miniredis::storage::WalRecord;
using miniredis::storage::WalSyncPolicy;
using miniredis::storage::WriteAheadLog;

TEST(WriteAheadLogTest, AppendsAndRecoversRecordsInOrder) {
    TemporaryDirectory directory;
    const auto path = directory.Path() / "appendonly.aof";
    {
        WriteAheadLog wal(path, WalSyncPolicy::Always, 1024);
        const auto stats = wal.Recover([](const WalRecord&) {});
        EXPECT_EQ(stats.records_processed, 0);
        wal.StartSyncWorker();
        wal.Append(WalRecord{WalOperation::Set, "one", "first", std::nullopt});
        wal.Append(WalRecord{WalOperation::Set, "two", "second", 4102444800000});
        wal.Append(WalRecord{WalOperation::Delete, "one", {}, std::nullopt});
        wal.Append(WalRecord{WalOperation::FlushDatabase, {}, {}, std::nullopt});
        wal.Shutdown();
    }

    WriteAheadLog reopened(path, WalSyncPolicy::Always, 1024);
    std::vector<WalRecord> records;
    const auto stats =
        reopened.Recover([&records](const WalRecord& record) {
            records.push_back(record);
        });
    EXPECT_EQ(stats.records_processed, 4);
    EXPECT_EQ(stats.set_operations, 2);
    EXPECT_EQ(stats.delete_operations, 1);
    EXPECT_EQ(stats.flushdb_operations, 1);
    ASSERT_EQ(records.size(), 4);
    EXPECT_EQ(records[0].key, "one");
    EXPECT_EQ(records[1].value, "second");
    EXPECT_EQ(records[1].expiration_unix_ms, 4102444800000);
    EXPECT_EQ(records[2].operation, WalOperation::Delete);
    EXPECT_EQ(records[3].operation, WalOperation::FlushDatabase);
    reopened.StartSyncWorker();
    reopened.Shutdown();
}

TEST(WriteAheadLogTest, RecoversAnEmptyFile) {
    TemporaryDirectory directory;
    WriteAheadLog wal(directory.Path() / "empty.aof", WalSyncPolicy::Always,
                      1024);

    const auto stats = wal.Recover([](const WalRecord&) {});

    EXPECT_EQ(stats.records_processed, 0);
    wal.StartSyncWorker();
    wal.Shutdown();
}

TEST(WriteAheadLogTest, TruncatesAndReportsAnIncompleteTrailingRecord) {
    TemporaryDirectory directory;
    const auto path = directory.Path() / "partial.aof";
    {
        WriteAheadLog wal(path, WalSyncPolicy::Always, 1024);
        static_cast<void>(wal.Recover([](const WalRecord&) {}));
        wal.StartSyncWorker();
        wal.Append(WalRecord{WalOperation::Set, "key", "value", std::nullopt});
        wal.Shutdown();
    }
    {
        std::ofstream output(path, std::ios::binary | std::ios::app);
        output.write("MRWL", 4);
    }

    WriteAheadLog wal(path, WalSyncPolicy::Always, 1024);
    const auto stats = wal.Recover([](const WalRecord&) {});

    EXPECT_EQ(stats.records_processed, 1);
    EXPECT_TRUE(stats.incomplete_trailing_record);
    EXPECT_FALSE(stats.corrupted_trailing_record);
    wal.StartSyncWorker();
    wal.Append(WalRecord{WalOperation::Delete, "key", {}, std::nullopt});
    wal.Shutdown();

    WriteAheadLog reopened(path, WalSyncPolicy::Always, 1024);
    const auto reopened_stats =
        reopened.Recover([](const WalRecord&) {});
    EXPECT_EQ(reopened_stats.records_processed, 2);
    reopened.StartSyncWorker();
    reopened.Shutdown();
}

TEST(WriteAheadLogTest, TruncatesAndReportsACorruptedFinalChecksum) {
    TemporaryDirectory directory;
    const auto path = directory.Path() / "checksum.aof";
    {
        WriteAheadLog wal(path, WalSyncPolicy::Always, 1024);
        static_cast<void>(wal.Recover([](const WalRecord&) {}));
        wal.StartSyncWorker();
        wal.Append(WalRecord{WalOperation::Set, "key", "value", std::nullopt});
        wal.Shutdown();
    }
    {
        std::fstream file(path, std::ios::binary | std::ios::in | std::ios::out);
        file.seekg(-1, std::ios::end);
        char byte = 0;
        file.read(&byte, 1);
        byte = static_cast<char>(byte ^ 0x80);
        file.seekp(-1, std::ios::end);
        file.write(&byte, 1);
    }

    WriteAheadLog wal(path, WalSyncPolicy::Always, 1024);
    std::size_t replayed = 0;
    const auto stats =
        wal.Recover([&replayed](const WalRecord&) { ++replayed; });

    EXPECT_EQ(replayed, 0);
    EXPECT_EQ(stats.records_processed, 0);
    EXPECT_TRUE(stats.corrupted_trailing_record);
    EXPECT_EQ(std::filesystem::file_size(path), 0);
    wal.StartSyncWorker();
    wal.Shutdown();
}

TEST(WriteAheadLogTest, TruncatesACorruptedFinalMagicMarker) {
    TemporaryDirectory directory;
    const auto path = directory.Path() / "magic.aof";
    {
        WriteAheadLog wal(path, WalSyncPolicy::Always, 1024);
        static_cast<void>(wal.Recover([](const WalRecord&) {}));
        wal.StartSyncWorker();
        wal.Append(WalRecord{WalOperation::FlushDatabase, {}, {}, std::nullopt});
        wal.Shutdown();
    }
    {
        std::fstream file(path, std::ios::binary | std::ios::in | std::ios::out);
        file.seekp(0);
        file.put('X');
    }

    WriteAheadLog wal(path, WalSyncPolicy::Always, 1024);
    const auto stats = wal.Recover([](const WalRecord&) {});
    EXPECT_TRUE(stats.corrupted_trailing_record);
    EXPECT_EQ(stats.records_processed, 0);
    EXPECT_EQ(std::filesystem::file_size(path), 0);
    wal.StartSyncWorker();
    wal.Shutdown();
}

TEST(WriteAheadLogTest, RejectsCorruptionBeforeTheEndOfTheLog) {
    TemporaryDirectory directory;
    const auto path = directory.Path() / "middle-corruption.aof";
    {
        WriteAheadLog wal(path, WalSyncPolicy::Always, 1024);
        static_cast<void>(wal.Recover([](const WalRecord&) {}));
        wal.StartSyncWorker();
        wal.Append(WalRecord{WalOperation::Set, "a", "b", std::nullopt});
        wal.Append(WalRecord{WalOperation::Set, "c", "d", std::nullopt});
        wal.Shutdown();
    }
    {
        std::fstream file(path, std::ios::binary | std::ios::in | std::ios::out);
        file.seekg(25);
        char byte = 0;
        file.read(&byte, 1);
        byte = static_cast<char>(byte ^ 0x40);
        file.seekp(25);
        file.write(&byte, 1);
    }

    WriteAheadLog wal(path, WalSyncPolicy::Always, 1024);
    EXPECT_THROW(static_cast<void>(wal.Recover([](const WalRecord&) {})),
                 miniredis::storage::WalError);
}

TEST(WriteAheadLogTest, DetectsAnUnsupportedTrailingRecordVersion) {
    TemporaryDirectory directory;
    const auto path = directory.Path() / "version.aof";
    {
        WriteAheadLog wal(path, WalSyncPolicy::Always, 1024);
        static_cast<void>(wal.Recover([](const WalRecord&) {}));
        wal.StartSyncWorker();
        wal.Append(WalRecord{WalOperation::FlushDatabase, {}, {}, std::nullopt});
        wal.Shutdown();
    }
    {
        std::fstream file(path, std::ios::binary | std::ios::in | std::ios::out);
        file.seekp(8);
        file.put(2);
    }

    WriteAheadLog wal(path, WalSyncPolicy::Always, 1024);
    EXPECT_THROW(static_cast<void>(wal.Recover([](const WalRecord&) {})),
                 miniredis::storage::WalError);
    EXPECT_EQ(std::filesystem::file_size(path), 16);
}

TEST(WriteAheadLogTest, RejectsOversizedRecordsWithoutPoisoningTheLog) {
    TemporaryDirectory directory;
    const auto path = directory.Path() / "limited.aof";
    WriteAheadLog wal(path, WalSyncPolicy::Always, 32);
    static_cast<void>(wal.Recover([](const WalRecord&) {}));
    wal.StartSyncWorker();

    EXPECT_THROW(
        wal.Append(WalRecord{WalOperation::Set, "key", "long-value",
                             std::nullopt}),
        miniredis::storage::WalError);
    EXPECT_NO_THROW(
        wal.Append(WalRecord{WalOperation::FlushDatabase, {}, {}, std::nullopt}));
    wal.Shutdown();
}

TEST(WriteAheadLogTest, SupportsEverySecondDurabilityAndReopening) {
    TemporaryDirectory directory;
    const auto path = directory.Path() / "everysec.aof";
    {
        WriteAheadLog wal(path, WalSyncPolicy::EverySecond, 1024);
        static_cast<void>(wal.Recover([](const WalRecord&) {}));
        wal.StartSyncWorker();
        wal.Append(WalRecord{WalOperation::Set, "key", "value", std::nullopt});
        wal.Shutdown();
    }

    WriteAheadLog reopened(path, WalSyncPolicy::Always, 1024);
    const auto stats = reopened.Recover([](const WalRecord&) {});
    EXPECT_EQ(stats.records_processed, 1);
    reopened.StartSyncWorker();
    reopened.Shutdown();
}

TEST(WriteAheadLogTest, ReportsFileOpenFailures) {
    TemporaryDirectory directory;

    EXPECT_THROW(
        WriteAheadLog(directory.Path(), WalSyncPolicy::Always, 1024),
        miniredis::storage::WalError);
}

}  // namespace
