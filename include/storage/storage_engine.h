#pragma once

#include "storage/compaction_strategy.h"
#include "storage/immutable_memtable.h"
#include "storage/sstable_reader.h"
#include "storage/wal.h"

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace miniredis::storage {

struct StorageEngineOptions {
    std::filesystem::path sstable_directory{"data/sstables"};
    std::size_t memtable_max_bytes{64U * 1024U * 1024U};
    std::size_t max_immutable_memtables{2};
    std::size_t sstable_block_size_bytes{4U * 1024U};
    bool sstable_checksum_enabled{true};
    std::size_t maximum_record_size{67108864};
    bool compaction_enabled{true};
    std::size_t level0_file_threshold{4};
    std::uint64_t level1_max_size_bytes{256U * 1024U * 1024U};
    std::size_t max_compaction_input_files{8};
    std::chrono::seconds compaction_interval{30};
    bool tombstone_cleanup_enabled{true};
    bool defer_compaction_until_recovery{false};
};

struct StorageStats {
    std::size_t total_sstable_count{0};
    std::array<std::size_t, 3> sstable_count_by_level{};
    std::uint64_t total_sstable_disk_usage_bytes{0};
    std::uint64_t compaction_jobs_completed{0};
    std::uint64_t compaction_failures{0};
    std::uint64_t records_processed{0};
    std::uint64_t records_discarded{0};
    std::uint64_t tombstones_retained{0};
    std::uint64_t tombstones_removed{0};
    std::uint64_t bytes_reclaimed{0};
    std::string last_compaction_error;
};

class StorageError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

class StorageEngine {
public:
    explicit StorageEngine(StorageEngineOptions options = {});
    ~StorageEngine();

    StorageEngine(const StorageEngine&) = delete;
    StorageEngine& operator=(const StorageEngine&) = delete;

    void Apply(const StorageRecord& record);
    void ApplyFlush(std::uint64_t sequence);
    void LoadSnapshotRecord(const StorageRecord& record);
    void SetSnapshotSequence(std::uint64_t sequence);
    void BeginSnapshot(std::uint64_t sequence,
                       const std::vector<std::string>& keys);
    void CommitSnapshot();
    void AbortSnapshot();
    void StartCompaction();

    [[nodiscard]] std::optional<StorageRecord> Get(
        std::string_view key) const;
    [[nodiscard]] std::vector<StorageRecord> Entries() const;
    [[nodiscard]] std::uint64_t ManifestSequence() const;
    [[nodiscard]] std::size_t SSTableCount() const;
    [[nodiscard]] StorageStats Stats() const;
    [[nodiscard]] bool CompactNow();
    void Shutdown();

private:
    struct SSTableEntry {
        std::shared_ptr<SSTableReader> reader;
        std::uint8_t level{0};
    };

    struct PendingTable {
        std::shared_ptr<const ImmutableMemtable> memtable;
        std::uint64_t table_id{0};
    };

    void LoadManifest();
    void WriteManifestLocked();
    void CleanupUnreferencedFiles();
    void CleanupObsoleteFilesLocked();
    void RotateActiveLocked(std::unique_lock<std::mutex>& lock);
    void FlushWorker();
    void CompactionWorker();
    [[nodiscard]] bool RunCompactionJob();
    [[nodiscard]] std::vector<CompactionTableInfo>
    CompactionTableInfoLocked() const;
    void RecordCompactionFailure(std::string message);
    [[nodiscard]] std::optional<StorageRecord> GetLocked(
        std::string_view key) const;
    [[nodiscard]] bool IsVisible(const StorageRecord& record,
                                bool from_sstable) const;

    StorageEngineOptions options_;
    mutable std::mutex mutex_;
    std::condition_variable flush_condition_;
    std::condition_variable compaction_condition_;
    std::condition_variable capacity_condition_;
    Memtable active_memtable_;
    std::deque<PendingTable> immutable_memtables_;
    std::shared_ptr<const ImmutableMemtable> flushing_memtable_;
    std::vector<SSTableEntry> sstables_;
    std::vector<std::filesystem::path> obsolete_file_candidates_;
    std::set<std::string, std::less<>> committed_snapshot_keys_;
    std::set<std::string, std::less<>> pending_snapshot_keys_;
    StorageStats stats_;
    std::uint64_t next_table_id_{1};
    std::uint64_t manifest_sequence_{0};
    std::uint64_t last_sequence_{0};
    std::uint64_t snapshot_sequence_{0};
    std::uint64_t committed_snapshot_sequence_{0};
    std::uint64_t pending_snapshot_sequence_{0};
    std::uint64_t clear_sequence_{0};
    bool stopping_{false};
    bool stopped_{false};
    bool compaction_requested_{false};
    bool compaction_running_{false};
    bool snapshot_in_progress_{false};
    std::exception_ptr flush_error_;
    std::thread flush_thread_;
    std::thread compaction_thread_;
};

}  // namespace miniredis::storage
