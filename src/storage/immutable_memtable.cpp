#include "storage/immutable_memtable.h"

#include <limits>
#include <utility>

namespace miniredis::storage {
namespace {

std::size_t RecordMemoryUsage(const StorageRecord& record) {
    constexpr std::size_t kOverhead = sizeof(StorageRecord) + 32;
    if (record.key.size() >
        std::numeric_limits<std::size_t>::max() - kOverhead) {
        return std::numeric_limits<std::size_t>::max();
    }
    const std::size_t key_usage = kOverhead + record.key.size();
    if (record.value.size() >
        std::numeric_limits<std::size_t>::max() - key_usage) {
        return std::numeric_limits<std::size_t>::max();
    }
    return key_usage + record.value.size();
}

}  // namespace

ImmutableMemtable::ImmutableMemtable(
    std::map<std::string, StorageRecord, std::less<>> records,
    std::uint64_t covered_sequence)
    : records_(std::move(records)), covered_sequence_(covered_sequence) {
    for (const auto& [key, record] : records_) {
        static_cast<void>(key);
        const std::size_t usage = RecordMemoryUsage(record);
        if (usage > std::numeric_limits<std::size_t>::max() -
                        approximate_memory_usage_) {
            approximate_memory_usage_ =
                std::numeric_limits<std::size_t>::max();
            break;
        }
        approximate_memory_usage_ += usage;
    }
}

std::optional<StorageRecord> ImmutableMemtable::Get(
    std::string_view key) const {
    const auto record = records_.find(key);
    if (record == records_.end()) {
        return std::nullopt;
    }
    return record->second;
}

std::vector<StorageRecord> ImmutableMemtable::Records() const {
    std::vector<StorageRecord> records;
    records.reserve(records_.size());
    for (const auto& [key, record] : records_) {
        static_cast<void>(key);
        records.push_back(record);
    }
    return records;
}

std::size_t ImmutableMemtable::ApproximateMemoryUsage() const noexcept {
    return approximate_memory_usage_;
}

std::uint64_t ImmutableMemtable::CoveredSequence() const noexcept {
    return covered_sequence_;
}

bool ImmutableMemtable::Empty() const noexcept {
    return records_.empty();
}

}  // namespace miniredis::storage
