#include "storage/compaction.h"

#include <map>
#include <utility>

namespace miniredis::storage {

CompactionMergeResult Compaction::Merge(
    const std::vector<StorageRecord>& input_records,
    const HasOlderVersion& has_older_version,
    bool tombstone_cleanup_enabled, std::int64_t now_unix_ms) {
    CompactionMergeResult result;
    result.records_processed = input_records.size();

    std::map<std::string, StorageRecord, std::less<>> newest_by_key;
    for (const StorageRecord& record : input_records) {
        auto existing = newest_by_key.find(record.key);
        if (existing == newest_by_key.end() ||
            record.sequence > existing->second.sequence) {
            newest_by_key.insert_or_assign(record.key, record);
        } else if (record.sequence == existing->second.sequence &&
                   record.snapshot_baseline &&
                   !existing->second.snapshot_baseline) {
            existing->second = record;
        }
    }

    result.records.reserve(newest_by_key.size());
    for (auto& [key, record] : newest_by_key) {
        static_cast<void>(key);
        const bool has_older = has_older_version && has_older_version(record);
        if (record.tombstone && tombstone_cleanup_enabled && !has_older) {
            ++result.tombstones_removed;
            continue;
        }
        if (record.tombstone) {
            ++result.tombstones_retained;
        } else if (record.expiration_unix_ms.has_value() &&
                   *record.expiration_unix_ms <= now_unix_ms && !has_older) {
            continue;
        }
        result.records.push_back(std::move(record));
    }
    result.records_discarded =
        result.records_processed - result.records.size();
    return result;
}

}  // namespace miniredis::storage
