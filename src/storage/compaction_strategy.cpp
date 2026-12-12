#include "storage/compaction_strategy.h"

#include <algorithm>
#include <limits>
#include <set>

namespace miniredis::storage {
namespace {

std::optional<CompactionPlan> SelectFromLevel(
    const std::vector<CompactionTableInfo>& tables, std::uint8_t source_level,
    std::uint8_t target_level, std::uint8_t overlap_level,
    std::size_t max_input_files) {
    std::vector<const CompactionTableInfo*> seeds;
    std::vector<const CompactionTableInfo*> overlapping;
    for (const CompactionTableInfo& table : tables) {
        if (table.level == source_level) {
            seeds.push_back(&table);
        } else if (table.level == overlap_level) {
            overlapping.push_back(&table);
        }
    }
    std::sort(seeds.begin(), seeds.end(),
              [](const auto* left, const auto* right) {
                  if (left->maximum_sequence != right->maximum_sequence) {
                      return left->maximum_sequence < right->maximum_sequence;
                  }
                  return left->table_id < right->table_id;
              });

    const std::size_t maximum_seed_count =
        std::min(max_input_files, seeds.size());
    for (std::size_t seed_count = maximum_seed_count; seed_count > 0;
         --seed_count) {
        std::set<std::uint64_t> selected;
        std::string smallest_key = seeds.front()->smallest_key;
        std::string largest_key = seeds.front()->largest_key;
        for (std::size_t index = 0; index < seed_count; ++index) {
            selected.insert(seeds[index]->table_id);
            smallest_key =
                std::min(smallest_key, seeds[index]->smallest_key);
            largest_key =
                std::max(largest_key, seeds[index]->largest_key);
        }
        bool range_changed = true;
        while (range_changed && selected.size() <= max_input_files) {
            range_changed = false;
            for (const CompactionTableInfo* candidate : overlapping) {
                if (selected.contains(candidate->table_id) ||
                    candidate->smallest_key > largest_key ||
                    candidate->largest_key < smallest_key) {
                    continue;
                }
                selected.insert(candidate->table_id);
                smallest_key = std::min(smallest_key, candidate->smallest_key);
                largest_key = std::max(largest_key, candidate->largest_key);
                range_changed = true;
                if (selected.size() > max_input_files) {
                    break;
                }
            }
        }
        if (selected.size() > max_input_files) {
            continue;
        }
        CompactionPlan plan;
        plan.input_table_ids.assign(selected.begin(), selected.end());
        plan.source_level = source_level;
        plan.target_level = target_level;
        return plan;
    }
    return std::nullopt;
}

}  // namespace

std::optional<CompactionPlan> LeveledCompactionStrategy::Select(
    const std::vector<CompactionTableInfo>& tables,
    const LeveledCompactionOptions& options) {
    if (options.level0_file_threshold == 0 || options.max_input_files < 2) {
        return std::nullopt;
    }

    const std::size_t level0_count = static_cast<std::size_t>(
        std::count_if(tables.begin(), tables.end(), [](const auto& table) {
            return table.level == 0;
        }));
    if (level0_count >= options.level0_file_threshold) {
        auto plan = SelectFromLevel(tables, 0, 1, 1, options.max_input_files);
        if (plan.has_value()) {
            return plan;
        }
    }

    std::uint64_t level1_size = 0;
    for (const CompactionTableInfo& table : tables) {
        if (table.level != 1) {
            continue;
        }
        if (table.size_bytes >
            std::numeric_limits<std::uint64_t>::max() - level1_size) {
            level1_size = std::numeric_limits<std::uint64_t>::max();
            break;
        }
        level1_size += table.size_bytes;
    }
    if (level1_size > options.level1_max_size_bytes) {
        return SelectFromLevel(tables, 1, 2, 2, options.max_input_files);
    }
    return std::nullopt;
}

}  // namespace miniredis::storage
