#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "storage/snapshot.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <limits>
#include <string>
#include <utility>

namespace miniredis::storage {
namespace {

constexpr std::array<unsigned char, 4> kMagic{'M', 'R', 'D', 'S'};
constexpr std::uint16_t kFormatVersion = 1;
constexpr std::uint16_t kHeaderSize = 36;
constexpr std::size_t kRecordHeaderSize = 13;
constexpr std::size_t kChecksumSize = 4;
constexpr std::size_t kMinimumRecordSize = kRecordHeaderSize + kChecksumSize;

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

class ScopedHandle {
public:
    explicit ScopedHandle(HANDLE handle) : handle_(handle) {}
    ~ScopedHandle() {
        if (handle_ != INVALID_HANDLE_VALUE) {
            CloseHandle(handle_);
        }
    }

    ScopedHandle(const ScopedHandle&) = delete;
    ScopedHandle& operator=(const ScopedHandle&) = delete;
    ScopedHandle(ScopedHandle&& other) noexcept : handle_(other.Release()) {}
    ScopedHandle& operator=(ScopedHandle&& other) noexcept {
        if (this != &other) {
            if (handle_ != INVALID_HANDLE_VALUE) {
                CloseHandle(handle_);
            }
            handle_ = other.Release();
        }
        return *this;
    }

    HANDLE Get() const noexcept {
        return handle_;
    }

    HANDLE Release() noexcept {
        const HANDLE handle = handle_;
        handle_ = INVALID_HANDLE_VALUE;
        return handle;
    }

private:
    HANDLE handle_;
};

class ScopedPathCleanup {
public:
    explicit ScopedPathCleanup(std::filesystem::path path)
        : path_(std::move(path)) {}

    ~ScopedPathCleanup() {
        if (active_) {
            DeleteFileW(path_.c_str());
        }
    }

    void Release() noexcept {
        active_ = false;
    }

private:
    std::filesystem::path path_;
    bool active_{true};
};

void Seek(HANDLE file, std::uint64_t offset) {
    LARGE_INTEGER position{};
    position.QuadPart = static_cast<LONGLONG>(offset);
    if (!SetFilePointerEx(file, position, nullptr, FILE_BEGIN)) {
        throw SnapshotError(WindowsError("Seeking snapshot", GetLastError()));
    }
}

std::uint64_t FileSize(HANDLE file) {
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file, &size) || size.QuadPart < 0) {
        throw SnapshotError(
            WindowsError("Reading snapshot size", GetLastError()));
    }
    return static_cast<std::uint64_t>(size.QuadPart);
}

bool ReadExact(HANDLE file, unsigned char* destination, std::size_t size) {
    std::size_t offset = 0;
    while (offset < size) {
        const DWORD requested = static_cast<DWORD>(
            std::min<std::size_t>(size - offset,
                                  std::numeric_limits<DWORD>::max()));
        DWORD received = 0;
        if (!ReadFile(file, destination + offset, requested, &received,
                      nullptr)) {
            throw SnapshotError(WindowsError("Reading snapshot", GetLastError()));
        }
        if (received == 0) {
            return false;
        }
        offset += received;
    }
    return true;
}

void WriteAll(HANDLE file, const unsigned char* data, std::size_t size) {
    std::size_t offset = 0;
    while (offset < size) {
        const DWORD requested = static_cast<DWORD>(
            std::min<std::size_t>(size - offset,
                                  std::numeric_limits<DWORD>::max()));
        DWORD written = 0;
        if (!WriteFile(file, data + offset, requested, &written, nullptr)) {
            throw SnapshotError(WindowsError("Writing snapshot", GetLastError()));
        }
        if (written == 0) {
            throw SnapshotError("Writing snapshot made no progress.");
        }
        offset += written;
    }
}

std::vector<unsigned char> EncodeHeader(const SnapshotMetadata& metadata) {
    if (metadata.created_unix_ms <= 0) {
        throw SnapshotError("Snapshot creation timestamp must be positive.");
    }
    std::vector<unsigned char> bytes;
    bytes.insert(bytes.end(), kMagic.begin(), kMagic.end());
    AppendU16(bytes, kFormatVersion);
    AppendU16(bytes, kHeaderSize);
    AppendU64(bytes, static_cast<std::uint64_t>(metadata.created_unix_ms));
    AppendU64(bytes, metadata.last_sequence);
    AppendU64(bytes, metadata.record_count);
    AppendU32(bytes, Crc32(bytes.data(), bytes.size()));
    return bytes;
}

std::vector<unsigned char> EncodeRecord(const SnapshotRecord& record,
                                        std::size_t max_record_size) {
    if (record.key.size() > std::numeric_limits<std::uint32_t>::max() ||
        record.value.size() > std::numeric_limits<std::uint32_t>::max()) {
        throw SnapshotError("Snapshot key or value exceeds the format limit.");
    }
    if (record.expiration_unix_ms.has_value() &&
        *record.expiration_unix_ms <= 0) {
        throw SnapshotError("Snapshot expiration timestamp must be positive.");
    }

    std::vector<unsigned char> bytes;
    AppendU32(bytes, 0);
    AppendU32(bytes, static_cast<std::uint32_t>(record.key.size()));
    AppendU32(bytes, static_cast<std::uint32_t>(record.value.size()));
    bytes.push_back(record.expiration_unix_ms.has_value() ? 1U : 0U);
    if (record.expiration_unix_ms.has_value()) {
        AppendU64(bytes,
                  static_cast<std::uint64_t>(*record.expiration_unix_ms));
    }
    bytes.insert(bytes.end(), record.key.begin(), record.key.end());
    bytes.insert(bytes.end(), record.value.begin(), record.value.end());

    if (bytes.size() > max_record_size - kChecksumSize ||
        bytes.size() + kChecksumSize >
            std::numeric_limits<std::uint32_t>::max()) {
        throw SnapshotError("Snapshot record exceeds the configured limit.");
    }
    const std::uint32_t total_size =
        static_cast<std::uint32_t>(bytes.size() + kChecksumSize);
    for (unsigned int index = 0; index < 4; ++index) {
        bytes[index] = static_cast<unsigned char>(total_size >> (index * 8));
    }
    AppendU32(bytes, Crc32(bytes.data(), bytes.size()));
    return bytes;
}

SnapshotMetadata ReadHeader(HANDLE file) {
    std::array<unsigned char, kHeaderSize> header{};
    if (!ReadExact(file, header.data(), header.size())) {
        throw SnapshotError("Snapshot header is incomplete.");
    }
    if (!std::equal(kMagic.begin(), kMagic.end(), header.begin())) {
        throw SnapshotError("Snapshot magic marker is invalid.");
    }
    if (ReadU16(header.data() + 4) != kFormatVersion) {
        throw SnapshotError("Unsupported snapshot format version.");
    }
    if (ReadU16(header.data() + 6) != kHeaderSize) {
        throw SnapshotError("Snapshot header length is invalid.");
    }
    if (ReadU32(header.data() + header.size() - kChecksumSize) !=
        Crc32(header.data(), header.size() - kChecksumSize)) {
        throw SnapshotError("Snapshot header checksum mismatch.");
    }
    const std::uint64_t created = ReadU64(header.data() + 8);
    if (created == 0 ||
        created >
            static_cast<std::uint64_t>(
                std::numeric_limits<std::int64_t>::max())) {
        throw SnapshotError("Snapshot creation timestamp is invalid.");
    }
    return SnapshotMetadata{static_cast<std::int64_t>(created),
                            ReadU64(header.data() + 16),
                            ReadU64(header.data() + 24)};
}

SnapshotRecord DecodeRecord(const std::vector<unsigned char>& bytes) {
    if (bytes.size() < kMinimumRecordSize) {
        throw SnapshotError("Snapshot record is too short.");
    }
    if (ReadU32(bytes.data() + bytes.size() - kChecksumSize) !=
        Crc32(bytes.data(), bytes.size() - kChecksumSize)) {
        throw SnapshotError("Snapshot record checksum mismatch.");
    }

    const std::uint32_t record_size = ReadU32(bytes.data());
    const std::uint32_t key_size = ReadU32(bytes.data() + 4);
    const std::uint32_t value_size = ReadU32(bytes.data() + 8);
    const unsigned char flags = bytes[12];
    if (record_size != bytes.size() || flags > 1) {
        throw SnapshotError("Snapshot record header is invalid.");
    }
    std::size_t cursor = kRecordHeaderSize;
    SnapshotRecord record;
    if (flags == 1) {
        if (bytes.size() < cursor + 8 + kChecksumSize) {
            throw SnapshotError("Snapshot expiration field is incomplete.");
        }
        const std::uint64_t timestamp = ReadU64(bytes.data() + cursor);
        cursor += 8;
        if (timestamp == 0 ||
            timestamp >
                static_cast<std::uint64_t>(
                    std::numeric_limits<std::int64_t>::max())) {
            throw SnapshotError("Snapshot expiration timestamp is invalid.");
        }
        record.expiration_unix_ms = static_cast<std::int64_t>(timestamp);
    }
    const std::size_t payload_end = bytes.size() - kChecksumSize;
    if (key_size > payload_end - cursor ||
        value_size > payload_end - cursor - key_size ||
        cursor + key_size + value_size != payload_end) {
        throw SnapshotError("Snapshot record lengths are invalid.");
    }
    record.key.assign(reinterpret_cast<const char*>(bytes.data() + cursor),
                      key_size);
    cursor += key_size;
    record.value.assign(reinterpret_cast<const char*>(bytes.data() + cursor),
                        value_size);
    return record;
}

SnapshotMetadata ValidateSnapshot(HANDLE file, std::size_t max_record_size) {
    const std::uint64_t file_size = FileSize(file);
    if (file_size < kHeaderSize) {
        throw SnapshotError("Snapshot file is incomplete.");
    }
    Seek(file, 0);
    const SnapshotMetadata metadata = ReadHeader(file);
    const std::uint64_t minimum_records =
        file_size - kHeaderSize >= kMinimumRecordSize
            ? (file_size - kHeaderSize) / kMinimumRecordSize
            : 0;
    if (metadata.record_count > minimum_records) {
        throw SnapshotError("Snapshot record count exceeds file bounds.");
    }

    std::uint64_t position = kHeaderSize;
    for (std::uint64_t index = 0; index < metadata.record_count; ++index) {
        if (file_size - position < kRecordHeaderSize) {
            throw SnapshotError("Snapshot record header is incomplete.");
        }
        std::array<unsigned char, kRecordHeaderSize> record_header{};
        if (!ReadExact(file, record_header.data(), record_header.size())) {
            throw SnapshotError("Snapshot record header is incomplete.");
        }
        const std::uint32_t record_size = ReadU32(record_header.data());
        if (record_size < kMinimumRecordSize ||
            record_size > max_record_size ||
            record_size > file_size - position) {
            throw SnapshotError("Snapshot record length is invalid.");
        }
        std::vector<unsigned char> bytes(record_size);
        std::copy(record_header.begin(), record_header.end(), bytes.begin());
        if (!ReadExact(file, bytes.data() + record_header.size(),
                       record_size - record_header.size())) {
            throw SnapshotError("Snapshot record is incomplete.");
        }
        static_cast<void>(DecodeRecord(bytes));
        position += record_size;
    }
    if (position != file_size) {
        throw SnapshotError("Snapshot has trailing or unindexed data.");
    }
    return metadata;
}

std::filesystem::path BackupPath(const std::filesystem::path& path) {
    std::filesystem::path backup = path;
    backup += L".bak";
    return backup;
}

bool PathExists(const std::filesystem::path& path) {
    const DWORD attributes = GetFileAttributesW(path.c_str());
    if (attributes != INVALID_FILE_ATTRIBUTES) {
        return true;
    }
    const DWORD error = GetLastError();
    if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) {
        return false;
    }
    throw SnapshotError(WindowsError("Checking snapshot path", error));
}

HANDLE OpenSnapshot(const std::filesystem::path& path) {
    const HANDLE file =
        CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        throw SnapshotError(WindowsError("Opening snapshot", GetLastError()));
    }
    return file;
}

void ReplaySnapshot(HANDLE file, const SnapshotMetadata& metadata,
                    std::size_t max_record_size,
                    const SnapshotStore::ReplayCallback& replay) {
    Seek(file, kHeaderSize);
    for (std::uint64_t index = 0; index < metadata.record_count; ++index) {
        std::array<unsigned char, kRecordHeaderSize> header{};
        if (!ReadExact(file, header.data(), header.size())) {
            throw SnapshotError("Snapshot changed while being restored.");
        }
        const std::uint32_t record_size = ReadU32(header.data());
        if (record_size < kMinimumRecordSize ||
            record_size > max_record_size) {
            throw SnapshotError("Snapshot record length changed during restore.");
        }
        std::vector<unsigned char> bytes(record_size);
        std::copy(header.begin(), header.end(), bytes.begin());
        if (!ReadExact(file, bytes.data() + header.size(),
                       record_size - header.size())) {
            throw SnapshotError("Snapshot record changed during restore.");
        }
        replay(DecodeRecord(bytes));
    }
}

bool IsValidSnapshot(const std::filesystem::path& path,
                     std::size_t max_record_size,
                     SnapshotMetadata& metadata) {
    if (!PathExists(path)) {
        return false;
    }
    ScopedHandle file(OpenSnapshot(path));
    metadata = ValidateSnapshot(file.Get(), max_record_size);
    return true;
}

}  // namespace

SnapshotStore::SnapshotStore(std::filesystem::path path,
                             std::size_t max_record_size)
    : path_(std::move(path)), max_record_size_(max_record_size) {
    if (path_.empty()) {
        throw std::invalid_argument("Snapshot path cannot be empty.");
    }
    if (max_record_size_ < kMinimumRecordSize ||
        max_record_size_ > std::numeric_limits<std::uint32_t>::max()) {
        throw std::invalid_argument("Invalid maximum snapshot record size.");
    }
}

SnapshotRecoveryInfo SnapshotStore::Load(const ReplayCallback& replay) const {
    if (!replay) {
        throw std::invalid_argument("Snapshot replay callback is required.");
    }
    SnapshotRecoveryInfo info;
    const std::filesystem::path backup_path = BackupPath(path_);

    const auto try_load = [this, &replay, &info](
                              const std::filesystem::path& candidate,
                              bool is_backup) {
        SnapshotMetadata metadata;
        ScopedHandle file(INVALID_HANDLE_VALUE);
        try {
            if (!PathExists(candidate)) {
                return false;
            }
            file = ScopedHandle(OpenSnapshot(candidate));
            metadata = ValidateSnapshot(file.Get(), max_record_size_);
        } catch (const SnapshotError&) {
            if (is_backup) {
                info.invalid_backup = true;
            } else {
                info.invalid_primary = true;
            }
            return false;
        }
        ReplaySnapshot(file.Get(), metadata, max_record_size_, replay);
        info.metadata = metadata;
        info.used_backup = is_backup;
        return true;
    };

    if (try_load(path_, false)) {
        return info;
    }
    if (try_load(backup_path, true)) {
        return info;
    }
    return info;
}

SnapshotMetadata SnapshotStore::Write(
    const std::vector<SnapshotRecord>& records,
    std::uint64_t last_sequence) const {
    const std::filesystem::path parent = path_.parent_path();
    try {
        if (!parent.empty()) {
            std::filesystem::create_directories(parent);
        }
    } catch (const std::filesystem::filesystem_error& error) {
        throw SnapshotError(error.what());
    }
    std::filesystem::path temporary_path = path_;
    temporary_path += L".tmp";
    ScopedPathCleanup temporary_cleanup(temporary_path);
    std::filesystem::path backup_path = BackupPath(path_);

    SnapshotMetadata metadata;
    metadata.created_unix_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count();
    metadata.last_sequence = last_sequence;
    metadata.record_count = records.size();

    try {
        ScopedHandle temporary_file(CreateFileW(
            temporary_path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ,
            nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
        if (temporary_file.Get() == INVALID_HANDLE_VALUE) {
            throw SnapshotError(
                WindowsError("Creating temporary snapshot", GetLastError()));
        }
        const std::vector<unsigned char> header = EncodeHeader(metadata);
        WriteAll(temporary_file.Get(), header.data(), header.size());
        for (const SnapshotRecord& record : records) {
            const std::vector<unsigned char> encoded =
                EncodeRecord(record, max_record_size_);
            WriteAll(temporary_file.Get(), encoded.data(), encoded.size());
        }
        if (!FlushFileBuffers(temporary_file.Get())) {
            throw SnapshotError(
                WindowsError("Syncing temporary snapshot", GetLastError()));
        }
        if (!CloseHandle(temporary_file.Release())) {
            throw SnapshotError(
                WindowsError("Closing temporary snapshot", GetLastError()));
        }

        ScopedHandle validation_file(OpenSnapshot(temporary_path));
        const SnapshotMetadata validated =
            ValidateSnapshot(validation_file.Get(), max_record_size_);
        if (validated.record_count != metadata.record_count ||
            validated.last_sequence != metadata.last_sequence) {
            throw SnapshotError("Temporary snapshot validation mismatch.");
        }
        if (!CloseHandle(validation_file.Release())) {
            throw SnapshotError(
                WindowsError("Closing validated temporary snapshot",
                             GetLastError()));
        }
    } catch (...) {
        DeleteFileW(temporary_path.c_str());
        throw;
    }

    bool primary_exists = PathExists(path_);
    bool primary_valid = false;
    if (primary_exists) {
        try {
            SnapshotMetadata ignored;
            primary_valid =
                IsValidSnapshot(path_, max_record_size_, ignored);
        } catch (const SnapshotError&) {
            primary_valid = false;
        }
    }

    if (primary_valid) {
        if (PathExists(backup_path) && !DeleteFileW(backup_path.c_str())) {
            const DWORD error = GetLastError();
            DeleteFileW(temporary_path.c_str());
            throw SnapshotError(
                WindowsError("Removing previous snapshot backup", error));
        }
        if (!ReplaceFileW(path_.c_str(), temporary_path.c_str(),
                          backup_path.c_str(), 0, nullptr, nullptr)) {
            const DWORD error = GetLastError();
            DeleteFileW(temporary_path.c_str());
            throw SnapshotError(
                WindowsError("Atomically replacing snapshot", error));
        }
    } else {
        if (primary_exists) {
            std::filesystem::path diagnostic_path = path_;
            const auto stamp = metadata.created_unix_ms;
            diagnostic_path += L".corrupt." + std::to_wstring(stamp);
            unsigned int suffix = 0;
            while (PathExists(diagnostic_path)) {
                diagnostic_path = path_;
                diagnostic_path += L".corrupt." + std::to_wstring(stamp) +
                                   L"." + std::to_wstring(++suffix);
            }
            if (!MoveFileExW(path_.c_str(), diagnostic_path.c_str(),
                             MOVEFILE_WRITE_THROUGH)) {
                const DWORD error = GetLastError();
                DeleteFileW(temporary_path.c_str());
                throw SnapshotError(
                    WindowsError("Preserving invalid snapshot", error));
            }
        }
        if (!MoveFileExW(temporary_path.c_str(), path_.c_str(),
                         MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            const DWORD error = GetLastError();
            DeleteFileW(temporary_path.c_str());
            throw SnapshotError(
                WindowsError("Installing snapshot", error));
        }
    }
    temporary_cleanup.Release();
    return metadata;
}

std::optional<SnapshotMetadata> SnapshotStore::BackupMetadata() const {
    SnapshotMetadata metadata;
    try {
        if (IsValidSnapshot(BackupPath(path_), max_record_size_, metadata)) {
            return metadata;
        }
    } catch (const SnapshotError&) {
    }
    return std::nullopt;
}

const std::filesystem::path& SnapshotStore::Path() const noexcept {
    return path_;
}

}  // namespace miniredis::storage
