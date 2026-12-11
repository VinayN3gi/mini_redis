#pragma once

#include "storage/memtable.h"

#include <cstdint>
#include <map>
#include <optional>
#include <string_view>
#include <vector>

namespace miniredis::storage {

class ImmutableMemtable {
public:
    ImmutableMemtable(std::map<std::string, StorageRecord, std::less<>> records,
                      std::uint64_t covered_sequence);

    [[nodiscard]] std::optional<StorageRecord> Get(
        std::string_view key) const;
    [[nodiscard]] std::vector<StorageRecord> Records() const;
    [[nodiscard]] std::size_t ApproximateMemoryUsage() const noexcept;
    [[nodiscard]] std::uint64_t CoveredSequence() const noexcept;
    [[nodiscard]] bool Empty() const noexcept;

private:
    std::map<std::string, StorageRecord, std::less<>> records_;
    std::size_t approximate_memory_usage_{0};
    std::uint64_t covered_sequence_{0};
};

}  // namespace miniredis::storage
