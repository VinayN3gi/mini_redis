#include "storage/sstable_reader.h"

#include "storage/storage_engine.h"

#include <algorithm>
#include <array>
#include <fstream>
#include <limits>
#include <vector>

namespace miniredis::storage {
namespace {

constexpr std::array<unsigned char, 4> kMagic{'M', 'R', 'S', 'T'};
constexpr std::uint16_t kVersion = 1;
constexpr std::uint16_t kHeaderSize = 48;
constexpr std::size_t kRecordHeaderSize = 29;
constexpr std::size_t kChecksumSize = 4;

std::uint16_t ReadU16(const unsigned char* input) {
    return static_cast<std::uint16_t>(input[0]) |
           (static_cast<std::uint16_t>(input[1]) << 8);
}

std::uint32_t ReadU32(const unsigned char* input) {
    std::uint32_t value = 0;
    for (unsigned int index = 0; index < 4; ++index) {
        value |= static_cast<std::uint32_t>(input[index]) << (index * 8);
    }
    return value;
}

std::uint64_t ReadU64(const unsigned char* input) {
    std::uint64_t value = 0;
    for (unsigned int index = 0; index < 8; ++index) {
        value |= static_cast<std::uint64_t>(input[index]) << (index * 8);
    }
    return value;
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

bool ReadExact(std::istream& input, unsigned char* destination,
               std::size_t size) {
    input.read(reinterpret_cast<char*>(destination),
               static_cast<std::streamsize>(size));
    return input.gcount() == static_cast<std::streamsize>(size);
}

StorageRecord DecodeRecord(const std::vector<unsigned char>& bytes,
                           bool checksums_enabled) {
    if (bytes.size() < kRecordHeaderSize + kChecksumSize ||
        ReadU32(bytes.data()) != bytes.size()) {
        throw StorageError("Invalid SSTable record header.");
    }
    const std::uint32_t expected_checksum =
        ReadU32(bytes.data() + bytes.size() - kChecksumSize);
    if (checksums_enabled &&
        expected_checksum != Crc32(bytes.data(), bytes.size() - kChecksumSize)) {
        throw StorageError("SSTable record checksum mismatch.");
    }

    const std::uint32_t key_size = ReadU32(bytes.data() + 4);
    const std::uint32_t value_size = ReadU32(bytes.data() + 8);
    const std::uint64_t sequence = ReadU64(bytes.data() + 12);
    const std::uint64_t expiration = ReadU64(bytes.data() + 20);
    const unsigned char flags = bytes[28];
    const std::size_t payload_end = bytes.size() - kChecksumSize;
    if (sequence == 0 || flags > 3 ||
        key_size > payload_end - kRecordHeaderSize ||
        value_size > payload_end - kRecordHeaderSize - key_size ||
        kRecordHeaderSize + key_size + value_size != payload_end ||
        (expiration >
         static_cast<std::uint64_t>(
             std::numeric_limits<std::int64_t>::max()))) {
        throw StorageError("SSTable record lengths or fields are invalid.");
    }
    if ((flags & 1U) != 0 && (value_size != 0 || expiration != 0)) {
        throw StorageError("Invalid SSTable tombstone.");
    }

    StorageRecord record;
    record.sequence = sequence;
    record.tombstone = (flags & 1U) != 0;
    record.snapshot_baseline = (flags & 2U) != 0;
    if (expiration != 0) {
        record.expiration_unix_ms = static_cast<std::int64_t>(expiration);
    }
    record.key.assign(
        reinterpret_cast<const char*>(bytes.data() + kRecordHeaderSize),
        key_size);
    record.value.assign(
        reinterpret_cast<const char*>(bytes.data() + kRecordHeaderSize +
                                      key_size),
        value_size);
    return record;
}

}  // namespace

SSTableReader::SSTableReader(std::filesystem::path path,
                             std::size_t maximum_record_size)
    : path_(std::move(path)), maximum_record_size_(maximum_record_size) {
    if (path_.empty() ||
        maximum_record_size_ < kRecordHeaderSize + kChecksumSize) {
        throw std::invalid_argument("Invalid SSTable reader settings.");
    }
    std::error_code file_error;
    const std::uint64_t file_size = std::filesystem::file_size(path_, file_error);
    if (file_error) {
        throw StorageError("Unable to read SSTable size: " +
                           file_error.message());
    }
    if (file_size < kHeaderSize) {
        throw StorageError("SSTable header is incomplete.");
    }

    std::ifstream input(path_, std::ios::binary);
    if (!input) {
        throw StorageError("Unable to open SSTable: " + path_.string());
    }
    std::array<unsigned char, kHeaderSize> header{};
    if (!ReadExact(input, header.data(), header.size()) ||
        !std::equal(kMagic.begin(), kMagic.end(), header.begin())) {
        throw StorageError("SSTable header is invalid.");
    }
    if (ReadU16(header.data() + 4) != kVersion ||
        ReadU16(header.data() + 6) != kHeaderSize) {
        throw StorageError("Unsupported or malformed SSTable header.");
    }
    if (header[40] > 1 || header[41] != 0 || header[42] != 0 ||
        header[43] != 0) {
        throw StorageError("SSTable header flags are invalid.");
    }
    checksums_enabled_ = header[40] == 1;
    const std::uint32_t header_checksum =
        ReadU32(header.data() + 44);
    if (checksums_enabled_ &&
        header_checksum != Crc32(header.data(), header.size() - 4)) {
        throw StorageError("SSTable header checksum mismatch.");
    }

    metadata_.table_id = ReadU64(header.data() + 8);
    metadata_.minimum_sequence = ReadU64(header.data() + 16);
    metadata_.maximum_sequence = ReadU64(header.data() + 24);
    metadata_.record_count = ReadU64(header.data() + 32);
    const std::uint64_t minimum_record_size =
        kRecordHeaderSize + kChecksumSize;
    if (metadata_.table_id == 0 ||
        metadata_.record_count >
            (file_size - kHeaderSize) / minimum_record_size ||
        (metadata_.record_count == 0 &&
         (metadata_.minimum_sequence != 0 ||
          metadata_.maximum_sequence != 0)) ||
        (metadata_.record_count != 0 &&
         (metadata_.minimum_sequence == 0 ||
          metadata_.maximum_sequence < metadata_.minimum_sequence))) {
        throw StorageError("SSTable metadata is invalid.");
    }

    std::uint64_t position = kHeaderSize;
    std::uint64_t actual_minimum = std::numeric_limits<std::uint64_t>::max();
    std::uint64_t actual_maximum = 0;
    std::string previous_key;
    bool has_previous_key = false;
    for (std::uint64_t index = 0; index < metadata_.record_count; ++index) {
        if (file_size - position < kRecordHeaderSize) {
            throw StorageError("SSTable record header is truncated.");
        }
        std::array<unsigned char, kRecordHeaderSize> record_header{};
        if (!ReadExact(input, record_header.data(), record_header.size())) {
            throw StorageError("SSTable record header is truncated.");
        }
        const std::uint32_t record_size = ReadU32(record_header.data());
        if (record_size < minimum_record_size ||
            record_size > maximum_record_size_ ||
            record_size > file_size - position) {
            throw StorageError("SSTable record length is invalid.");
        }
        std::vector<unsigned char> bytes(record_size);
        std::copy(record_header.begin(), record_header.end(), bytes.begin());
        if (!ReadExact(input, bytes.data() + record_header.size(),
                       record_size - record_header.size())) {
            throw StorageError("SSTable record is truncated.");
        }
        StorageRecord record = DecodeRecord(bytes, checksums_enabled_);
        if (has_previous_key && !(previous_key < record.key)) {
            throw StorageError("SSTable keys are not strictly sorted.");
        }
        previous_key = record.key;
        has_previous_key = true;
        if (record.sequence < metadata_.minimum_sequence ||
            record.sequence > metadata_.maximum_sequence) {
            throw StorageError("SSTable record sequence is out of range.");
        }
        index_.emplace(
            record.key,
            IndexEntry{position, record_size, record.sequence});
        if (!has_previous_key) {
            smallest_key_ = record.key;
        }
        largest_key_ = record.key;
        actual_minimum = std::min(actual_minimum, record.sequence);
        actual_maximum = std::max(actual_maximum, record.sequence);
        position += record_size;
    }
    if (position != file_size ||
        (metadata_.record_count != 0 &&
         (actual_minimum != metadata_.minimum_sequence ||
          actual_maximum != metadata_.maximum_sequence))) {
        throw StorageError("SSTable has trailing data or invalid sequence range.");
    }
}

std::optional<StorageRecord> SSTableReader::Get(std::string_view key) const {
    const auto entry = index_.find(key);
    if (entry == index_.end()) {
        return std::nullopt;
    }
    std::ifstream input(path_, std::ios::binary);
    if (!input) {
        throw StorageError("Unable to reopen SSTable: " + path_.string());
    }
    input.seekg(static_cast<std::streamoff>(entry->second.offset));
    if (!input) {
        throw StorageError("Unable to seek within SSTable.");
    }
    std::vector<unsigned char> bytes(entry->second.record_size);
    if (!ReadExact(input, bytes.data(), bytes.size())) {
        throw StorageError("SSTable record became truncated.");
    }
    StorageRecord record = DecodeRecord(bytes, checksums_enabled_);
    if (record.key != key || record.sequence != entry->second.sequence) {
        throw StorageError("SSTable index no longer matches its record.");
    }
    return record;
}

const SSTableMetadata& SSTableReader::Metadata() const noexcept {
    return metadata_;
}

const std::filesystem::path& SSTableReader::Path() const noexcept {
    return path_;
}

bool SSTableReader::ChecksumsEnabled() const noexcept {
    return checksums_enabled_;
}

std::vector<std::string> SSTableReader::Keys() const {
    std::vector<std::string> keys;
    keys.reserve(index_.size());
    for (const auto& [key, index] : index_) {
        static_cast<void>(index);
        keys.push_back(key);
    }
    return keys;
}

std::vector<StorageRecord> SSTableReader::Records() const {
    std::vector<StorageRecord> records;
    records.reserve(index_.size());
    for (const std::string& key : Keys()) {
        auto record = Get(key);
        if (!record.has_value()) {
            throw StorageError("SSTable key disappeared while reading records.");
        }
        records.push_back(std::move(*record));
    }
    return records;
}

const std::string& SSTableReader::SmallestKey() const noexcept {
    return smallest_key_;
}

const std::string& SSTableReader::LargestKey() const noexcept {
    return largest_key_;
}

}  // namespace miniredis::storage
