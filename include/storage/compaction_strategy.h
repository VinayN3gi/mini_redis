#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace miniredis::storage {

struct CompactionTableInfo {
    std::uint64_t table_id{0};
    std::uint8_t level{0};
    std::string smallest_key;
    std::string largest_key;
    std::uint64_t maximum_sequence{0};
    std::uint64_t size_bytes{0};
};

struct CompactionPlan {
    std::vector<std::uint64_t> input_table_ids;
    std::uint8_t source_level{0};
    std::uint8_t target_level{0};
};

struct LeveledCompactionOptions {
    std::size_t level0_file_threshold{4};
    std::uint64_t level1_max_size_bytes{256U * 1024U * 1024U};
    std::size_t max_input_files{8};
};

class LeveledCompactionStrategy {
public:
    [[nodiscard]] static std::optional<CompactionPlan> Select(
        const std::vector<CompactionTableInfo>& tables,
        const LeveledCompactionOptions& options);
};

}  // namespace miniredis::storage
