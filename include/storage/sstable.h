#pragma once

#include "storage/memtable.h"
#include "storage/sstable_reader.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <vector>

namespace miniredis::storage {

class SSTable {
public:
    [[nodiscard]] static SSTableMetadata Write(
        const std::filesystem::path& path, std::uint64_t table_id,
        const std::vector<StorageRecord>& sorted_records,
        bool checksums_enabled,
        std::size_t maximum_record_size = 67108864);
};

}  // namespace miniredis::storage
