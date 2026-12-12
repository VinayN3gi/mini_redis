#pragma once

#include "storage/memtable.h"

#include <cstdint>
#include <functional>
#include <vector>

namespace miniredis::storage {

struct CompactionMergeResult {
    std::vector<StorageRecord> records;
    std::uint64_t records_processed{0};
    std::uint64_t records_discarded{0};
    std::uint64_t tombstones_retained{0};
    std::uint64_t tombstones_removed{0};
};

class Compaction {
public:
    using HasOlderVersion =
        std::function<bool(const StorageRecord& newest_record)>;

    [[nodiscard]] static CompactionMergeResult Merge(
        const std::vector<StorageRecord>& input_records,
        const HasOlderVersion& has_older_version,
        bool tombstone_cleanup_enabled, std::int64_t now_unix_ms);
};

}  // namespace miniredis::storage
