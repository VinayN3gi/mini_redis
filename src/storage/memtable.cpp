#include "storage/memtable.h"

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

void Memtable::Put(StorageRecord record) {
    const std::lock_guard lock(mutex_);
    const auto existing = records_.find(record.key);
    if (existing != records_.end()) {
        if (existing->second.sequence > record.sequence) {
            return;
        }
        const std::size_t old_usage = RecordMemoryUsage(existing->second);
        approximate_memory_usage_ =
            old_usage > approximate_memory_usage_
                ? 0
                : approximate_memory_usage_ - old_usage;
    }
    const std::size_t new_usage = RecordMemoryUsage(record);
    if (new_usage >
        std::numeric_limits<std::size_t>::max() - approximate_memory_usage_) {
        approximate_memory_usage_ = std::numeric_limits<std::size_t>::max();
    } else {
        approximate_memory_usage_ += new_usage;
    }
    records_.insert_or_assign(record.key, std::move(record));
}

std::optional<StorageRecord> Memtable::Get(std::string_view key) const {
    const std::lock_guard lock(mutex_);
    const auto record = records_.find(key);
    if (record == records_.end()) {
        return std::nullopt;
    }
    return record->second;
}

std::vector<StorageRecord> Memtable::Records() const {
    const std::lock_guard lock(mutex_);
    std::vector<StorageRecord> records;
    records.reserve(records_.size());
    for (const auto& [key, record] : records_) {
        static_cast<void>(key);
        records.push_back(record);
    }
    return records;
}

std::size_t Memtable::ApproximateMemoryUsage() const {
    const std::lock_guard lock(mutex_);
    return approximate_memory_usage_;
}

bool Memtable::Empty() const {
    const std::lock_guard lock(mutex_);
    return records_.empty();
}

void Memtable::Clear() {
    const std::lock_guard lock(mutex_);
    records_.clear();
    approximate_memory_usage_ = 0;
}

std::map<std::string, StorageRecord, std::less<>> Memtable::Freeze() {
    const std::lock_guard lock(mutex_);
    std::map<std::string, StorageRecord, std::less<>> frozen;
    frozen.swap(records_);
    approximate_memory_usage_ = 0;
    return frozen;
}

}  // namespace miniredis::storage
