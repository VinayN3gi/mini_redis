#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace miniredis::storage {

struct StorageRecord {
    std::string key;
    std::string value;
    std::uint64_t sequence{0};
    std::optional<std::int64_t> expiration_unix_ms;
    bool tombstone{false};
    bool snapshot_baseline{false};
};

class Memtable {
public:
    void Put(StorageRecord record);
    [[nodiscard]] std::optional<StorageRecord> Get(
        std::string_view key) const;
    [[nodiscard]] std::vector<StorageRecord> Records() const;
    [[nodiscard]] std::size_t ApproximateMemoryUsage() const;
    [[nodiscard]] bool Empty() const;
    void Clear();
    [[nodiscard]] std::map<std::string, StorageRecord, std::less<>> Freeze();

private:
    mutable std::mutex mutex_;
    std::map<std::string, StorageRecord, std::less<>> records_;
    std::size_t approximate_memory_usage_{0};
};

}  // namespace miniredis::storage
