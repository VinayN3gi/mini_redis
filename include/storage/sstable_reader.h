#pragma once

#include "storage/memtable.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace miniredis::storage {

struct SSTableMetadata {
    std::uint64_t table_id{0};
    std::uint64_t minimum_sequence{0};
    std::uint64_t maximum_sequence{0};
    std::uint64_t record_count{0};
};

class SSTableReader {
public:
    explicit SSTableReader(std::filesystem::path path,
                           std::size_t maximum_record_size =
                               67108864);

    [[nodiscard]] std::optional<StorageRecord> Get(
        std::string_view key) const;
    [[nodiscard]] const SSTableMetadata& Metadata() const noexcept;
    [[nodiscard]] const std::filesystem::path& Path() const noexcept;
    [[nodiscard]] bool ChecksumsEnabled() const noexcept;
    [[nodiscard]] std::vector<std::string> Keys() const;
    [[nodiscard]] std::vector<StorageRecord> Records() const;
    [[nodiscard]] const std::string& SmallestKey() const noexcept;
    [[nodiscard]] const std::string& LargestKey() const noexcept;

private:
    struct IndexEntry {
        std::uint64_t offset{0};
        std::uint32_t record_size{0};
        std::uint64_t sequence{0};
    };

    std::filesystem::path path_;
    SSTableMetadata metadata_;
    std::size_t maximum_record_size_;
    bool checksums_enabled_{true};
    std::map<std::string, IndexEntry, std::less<>> index_;
    std::string smallest_key_;
    std::string largest_key_;
};

}  // namespace miniredis::storage
