#pragma once

#include "storage/immutable_memtable.h"
#include "storage/sstable_reader.h"
#include "storage/wal.h"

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

    [[nodiscard]] std::optional<StorageRecord> Get(
        std::string_view key) const;
    [[nodiscard]] std::vector<StorageRecord> Entries() const;
    [[nodiscard]] std::uint64_t ManifestSequence() const;
    [[nodiscard]] std::size_t SSTableCount() const;
    void Shutdown();

private:
    struct PendingTable {
        std::shared_ptr<const ImmutableMemtable> memtable;
        std::uint64_t table_id{0};
    };

    void LoadManifest();
    void WriteManifestLocked();
    void RotateActiveLocked(std::unique_lock<std::mutex>& lock);
    void FlushWorker();
    [[nodiscard]] std::optional<StorageRecord> GetLocked(
        std::string_view key) const;
    [[nodiscard]] bool IsVisible(const StorageRecord& record,
                                bool from_sstable) const;

    StorageEngineOptions options_;
    mutable std::mutex mutex_;
    std::condition_variable flush_condition_;
    std::condition_variable capacity_condition_;
    Memtable active_memtable_;
    std::deque<PendingTable> immutable_memtables_;
    std::shared_ptr<const ImmutableMemtable> flushing_memtable_;
    std::vector<std::shared_ptr<SSTableReader>> sstables_;
    std::uint64_t next_table_id_{1};
    std::uint64_t manifest_sequence_{0};
    std::uint64_t last_sequence_{0};
    std::uint64_t snapshot_sequence_{0};
    std::uint64_t clear_sequence_{0};
    bool stopping_{false};
    bool stopped_{false};
    std::exception_ptr flush_error_;
    std::thread flush_thread_;
};

}  // namespace miniredis::storage
