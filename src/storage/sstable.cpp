#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "storage/sstable.h"
#include "storage/storage_engine.h"

#include <algorithm>
#include <array>
#include <limits>
#include <string>

namespace miniredis::storage {
namespace {

constexpr std::array<unsigned char, 4> kMagic{'M', 'R', 'S', 'T'};
constexpr std::uint16_t kVersion = 1;
constexpr std::uint16_t kHeaderSize = 48;
constexpr std::size_t kRecordHeaderSize = 29;
constexpr std::size_t kChecksumSize = 4;

std::string WindowsError(const char* operation, DWORD error) {
    return std::string(operation) + " failed with Windows error " +
           std::to_string(error) + ".";
}

void AppendU16(std::vector<unsigned char>& output, std::uint16_t value) {
    output.push_back(static_cast<unsigned char>(value));
    output.push_back(static_cast<unsigned char>(value >> 8));
}

void AppendU32(std::vector<unsigned char>& output, std::uint32_t value) {
    for (unsigned int shift = 0; shift < 32; shift += 8) {
        output.push_back(static_cast<unsigned char>(value >> shift));
    }
}

void AppendU64(std::vector<unsigned char>& output, std::uint64_t value) {
    for (unsigned int shift = 0; shift < 64; shift += 8) {
        output.push_back(static_cast<unsigned char>(value >> shift));
    }
}

std::uint32_t Crc32(const unsigned char* data, std::size_t size) {
    std::uint32_t crc = 0xffffffffU;
    for (std::size_t index = 0; index < size; ++index) {
        crc ^= data[index];
        for (unsigned int bit = 0; bit < 8; ++bit) {
            const std::uint32_t mask = 0U - (crc & 1U);
            crc = (crc >> 1) ^ (0xedb88320U & mask);
        }
    }
    return ~crc;
}

void WriteAll(HANDLE file, const unsigned char* data, std::size_t size) {
    std::size_t offset = 0;
    while (offset < size) {
        const DWORD requested = static_cast<DWORD>(
            std::min<std::size_t>(size - offset,
                                  std::numeric_limits<DWORD>::max()));
        DWORD written = 0;
        if (!WriteFile(file, data + offset, requested, &written, nullptr)) {
            throw StorageError(WindowsError("Writing SSTable", GetLastError()));
        }
        if (written == 0) {
            throw StorageError("Writing SSTable made no progress.");
        }
        offset += written;
    }
}

std::vector<unsigned char> MakeHeader(const SSTableMetadata& metadata,
                                     bool checksums_enabled) {
    std::vector<unsigned char> bytes;
    bytes.insert(bytes.end(), kMagic.begin(), kMagic.end());
    AppendU16(bytes, kVersion);
    AppendU16(bytes, kHeaderSize);
    AppendU64(bytes, metadata.table_id);
    AppendU64(bytes, metadata.minimum_sequence);
    AppendU64(bytes, metadata.maximum_sequence);
    AppendU64(bytes, metadata.record_count);
    bytes.push_back(checksums_enabled ? 1U : 0U);
    bytes.insert(bytes.end(), 3, 0);
    AppendU32(bytes, checksums_enabled ? Crc32(bytes.data(), bytes.size()) : 0);
    return bytes;
}

std::vector<unsigned char> EncodeRecord(const StorageRecord& record,
                                        bool checksums_enabled,
                                        std::size_t maximum_record_size) {
    if (record.sequence == 0 ||
        record.key.size() > std::numeric_limits<std::uint32_t>::max() ||
        record.value.size() > std::numeric_limits<std::uint32_t>::max()) {
        throw StorageError("SSTable record fields exceed the format limits.");
    }
    if (record.tombstone &&
        (!record.value.empty() || record.expiration_unix_ms.has_value())) {
        throw StorageError("Invalid SSTable tombstone record.");
    }
    if (record.expiration_unix_ms.has_value() &&
        *record.expiration_unix_ms <= 0) {
        throw StorageError("SSTable expiration timestamp must be positive.");
    }

    std::vector<unsigned char> bytes;
    AppendU32(bytes, 0);
    AppendU32(bytes, static_cast<std::uint32_t>(record.key.size()));
    AppendU32(bytes, static_cast<std::uint32_t>(record.value.size()));
    AppendU64(bytes, record.sequence);
    AppendU64(bytes, record.expiration_unix_ms.has_value()
                         ? static_cast<std::uint64_t>(
                               *record.expiration_unix_ms)
                         : 0);
    bytes.push_back(static_cast<unsigned char>(
        (record.tombstone ? 1U : 0U) |
        (record.snapshot_baseline ? 2U : 0U)));
    bytes.insert(bytes.end(), record.key.begin(), record.key.end());
    bytes.insert(bytes.end(), record.value.begin(), record.value.end());

    if (bytes.size() > maximum_record_size - kChecksumSize ||
        bytes.size() + kChecksumSize >
            std::numeric_limits<std::uint32_t>::max()) {
        throw StorageError("SSTable record exceeds the configured limit.");
    }
    const std::uint32_t record_size =
        static_cast<std::uint32_t>(bytes.size() + kChecksumSize);
    for (unsigned int index = 0; index < 4; ++index) {
        bytes[index] = static_cast<unsigned char>(record_size >> (index * 8));
    }
    AppendU32(bytes, checksums_enabled
                         ? Crc32(bytes.data(), bytes.size())
                         : 0);
    return bytes;
}

}  // namespace

SSTableMetadata SSTable::Write(
    const std::filesystem::path& path, std::uint64_t table_id,
    const std::vector<StorageRecord>& sorted_records, bool checksums_enabled,
    std::size_t maximum_record_size) {
    if (path.empty() || table_id == 0 ||
        maximum_record_size < kRecordHeaderSize + kChecksumSize) {
        throw std::invalid_argument("Invalid SSTable output settings.");
    }

    SSTableMetadata metadata;
    metadata.table_id = table_id;
    metadata.record_count = sorted_records.size();
    if (!sorted_records.empty()) {
        metadata.minimum_sequence = std::numeric_limits<std::uint64_t>::max();
        for (const StorageRecord& record : sorted_records) {
            metadata.minimum_sequence =
                std::min(metadata.minimum_sequence, record.sequence);
            metadata.maximum_sequence =
                std::max(metadata.maximum_sequence, record.sequence);
        }
    }
    for (std::size_t index = 1; index < sorted_records.size(); ++index) {
        if (!(sorted_records[index - 1].key < sorted_records[index].key)) {
            throw StorageError("SSTable records must have strictly sorted keys.");
        }
    }

    const HANDLE file =
        CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                    FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        throw StorageError(WindowsError("Creating SSTable", GetLastError()));
    }

    std::string failure;
    try {
        const std::vector<unsigned char> header =
            MakeHeader(metadata, checksums_enabled);
        WriteAll(file, header.data(), header.size());
        for (const StorageRecord& record : sorted_records) {
            const std::vector<unsigned char> bytes =
                EncodeRecord(record, checksums_enabled, maximum_record_size);
            WriteAll(file, bytes.data(), bytes.size());
        }
        if (!FlushFileBuffers(file)) {
            throw StorageError(WindowsError("Syncing SSTable", GetLastError()));
        }
    } catch (const std::exception& error) {
        failure = error.what();
    }
    if (!CloseHandle(file) && failure.empty()) {
        failure = WindowsError("Closing SSTable", GetLastError());
    }
    if (!failure.empty()) {
        DeleteFileW(path.c_str());
        throw StorageError(failure);
    }
    return metadata;
}

}  // namespace miniredis::storage
