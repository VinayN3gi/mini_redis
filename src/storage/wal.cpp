#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "storage/wal.h"

#include <algorithm>
#include <array>
#include <condition_variable>
#include <limits>
#include <mutex>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace miniredis::storage {
namespace {

constexpr std::array<unsigned char, 4> kMagic{'M', 'R', 'W', 'L'};
constexpr std::uint16_t kLegacyFormatVersion = 1;
constexpr std::uint16_t kFormatVersion = 2;
constexpr std::size_t kLegacyHeaderSize = 12;
constexpr std::size_t kHeaderSize = 20;
constexpr std::size_t kChecksumSize = 4;
constexpr std::size_t kMinimumLegacyRecordSize =
    kLegacyHeaderSize + kChecksumSize;
constexpr std::size_t kMinimumRecordSize = kHeaderSize + kChecksumSize;

std::string WindowsError(const char* operation, DWORD error) {
    return std::string(operation) + " failed with Windows error " +
           std::to_string(error) + ".";
}

class UnsupportedWalVersion : public WalError {
public:
    using WalError::WalError;
};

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

std::vector<unsigned char> Encode(const WalRecord& record,
                                  std::size_t max_record_size) {
    if (record.sequence == 0) {
        throw WalError("WAL sequence number must be positive.");
    }
    std::vector<unsigned char> bytes;
    bytes.insert(bytes.end(), kMagic.begin(), kMagic.end());
    AppendU32(bytes, 0);
    AppendU16(bytes, kFormatVersion);
    bytes.push_back(static_cast<unsigned char>(record.operation));

    const bool has_expiration = record.expiration_unix_ms.has_value();
    bytes.push_back(has_expiration ? 1U : 0U);
    AppendU64(bytes, record.sequence);
    switch (record.operation) {
    case WalOperation::Set:
        if (record.key.size() > std::numeric_limits<std::uint32_t>::max() ||
            record.value.size() > std::numeric_limits<std::uint32_t>::max()) {
            throw WalError("WAL key or value exceeds the record format limit.");
        }
        AppendU32(bytes, static_cast<std::uint32_t>(record.key.size()));
        AppendU32(bytes, static_cast<std::uint32_t>(record.value.size()));
        if (has_expiration) {
            if (*record.expiration_unix_ms <= 0) {
                throw WalError("WAL expiration timestamp must be positive.");
            }
            AppendU64(bytes,
                      static_cast<std::uint64_t>(*record.expiration_unix_ms));
        }
        bytes.insert(bytes.end(), record.key.begin(), record.key.end());
        bytes.insert(bytes.end(), record.value.begin(), record.value.end());
        break;
    case WalOperation::Delete:
        if (has_expiration ||
            record.key.size() > std::numeric_limits<std::uint32_t>::max()) {
            throw WalError("Invalid WAL delete record.");
        }
        AppendU32(bytes, static_cast<std::uint32_t>(record.key.size()));
        bytes.insert(bytes.end(), record.key.begin(), record.key.end());
        break;
    case WalOperation::FlushDatabase:
        if (has_expiration || !record.key.empty() || !record.value.empty()) {
            throw WalError("Invalid WAL flush record.");
        }
        break;
    default:
        throw WalError("Unsupported WAL operation.");
    }

    if (bytes.size() > max_record_size - kChecksumSize ||
        bytes.size() + kChecksumSize >
            std::numeric_limits<std::uint32_t>::max()) {
        throw WalError("WAL record exceeds the configured maximum size.");
    }

    const std::uint32_t total_size =
        static_cast<std::uint32_t>(bytes.size() + kChecksumSize);
    for (unsigned int index = 0; index < 4; ++index) {
        bytes[4 + index] =
            static_cast<unsigned char>(total_size >> (index * 8));
    }
    AppendU32(bytes, Crc32(bytes.data(), bytes.size()));
    return bytes;
}

WalRecord Decode(const std::vector<unsigned char>& bytes) {
    if (bytes.size() < kMinimumLegacyRecordSize ||
        !std::equal(kMagic.begin(), kMagic.end(), bytes.begin())) {
        throw WalError("Invalid WAL record header.");
    }
    const std::uint16_t version = ReadU16(bytes.data() + 8);
    if (version != kLegacyFormatVersion && version != kFormatVersion) {
        throw UnsupportedWalVersion("Unsupported WAL record version.");
    }
    const std::size_t header_size =
        version == kLegacyFormatVersion ? kLegacyHeaderSize : kHeaderSize;
    if (bytes.size() < header_size + kChecksumSize) {
        throw WalError("WAL record is shorter than its versioned header.");
    }
    if (version == kFormatVersion &&
        bytes.size() < kMinimumRecordSize) {
        throw WalError("WAL record is shorter than its versioned header.");
    }
    if (ReadU32(bytes.data() + bytes.size() - kChecksumSize) !=
        Crc32(bytes.data(), bytes.size() - kChecksumSize)) {
        throw WalError("WAL record checksum mismatch.");
    }

    const auto operation = static_cast<WalOperation>(bytes[10]);
    const unsigned char flags = bytes[11];
    std::size_t cursor = header_size;
    WalRecord record;
    record.operation = operation;
    if (version == kFormatVersion) {
        record.sequence = ReadU64(bytes.data() + kLegacyHeaderSize);
        if (record.sequence == 0) {
            throw WalError("WAL sequence number must be positive.");
        }
    }

    if (operation == WalOperation::Set) {
        if (flags > 1 || bytes.size() < cursor + 8 + kChecksumSize) {
            throw WalError("Invalid WAL set record.");
        }
        const std::uint32_t key_size = ReadU32(bytes.data() + cursor);
        cursor += 4;
        const std::uint32_t value_size = ReadU32(bytes.data() + cursor);
        cursor += 4;
        if (flags == 1) {
            if (bytes.size() < cursor + 8 + kChecksumSize) {
                throw WalError("Incomplete WAL expiration field.");
            }
            const std::uint64_t timestamp = ReadU64(bytes.data() + cursor);
            cursor += 8;
            if (timestamp == 0 ||
                timestamp >
                    static_cast<std::uint64_t>(
                        std::numeric_limits<std::int64_t>::max())) {
                throw WalError("Invalid WAL expiration timestamp.");
            }
            record.expiration_unix_ms =
                static_cast<std::int64_t>(timestamp);
        }
        const std::size_t payload_end = bytes.size() - kChecksumSize;
        if (key_size > payload_end - cursor ||
            value_size > payload_end - cursor - key_size ||
            cursor + key_size + value_size != payload_end) {
            throw WalError("Invalid WAL set record lengths.");
        }
        record.key.assign(
            reinterpret_cast<const char*>(bytes.data() + cursor), key_size);
        cursor += key_size;
        record.value.assign(
            reinterpret_cast<const char*>(bytes.data() + cursor), value_size);
    } else if (operation == WalOperation::Delete) {
        if (flags != 0 || bytes.size() < cursor + 4 + kChecksumSize) {
            throw WalError("Invalid WAL delete record.");
        }
        const std::uint32_t key_size = ReadU32(bytes.data() + cursor);
        cursor += 4;
        if (key_size != bytes.size() - cursor - kChecksumSize) {
            throw WalError("Invalid WAL delete record length.");
        }
        record.key.assign(
            reinterpret_cast<const char*>(bytes.data() + cursor), key_size);
    } else if (operation == WalOperation::FlushDatabase) {
        if (flags != 0 || bytes.size() != header_size + kChecksumSize) {
            throw WalError("Invalid WAL flush record.");
        }
    } else {
        throw WalError("Unsupported WAL operation.");
    }
    return record;
}

}  // namespace

struct WriteAheadLog::Impl {
    Impl(std::filesystem::path wal_path, WalSyncPolicy policy,
         std::size_t maximum_record_size)
        : path(std::move(wal_path)),
          sync_policy(policy),
          max_record_size(maximum_record_size) {
        if (path.empty()) {
            throw std::invalid_argument("WAL path cannot be empty.");
        }
        if (sync_policy != WalSyncPolicy::Always &&
            sync_policy != WalSyncPolicy::EverySecond) {
            throw std::invalid_argument("Invalid WAL sync policy.");
        }
        if (max_record_size < kMinimumRecordSize ||
            max_record_size > std::numeric_limits<std::uint32_t>::max()) {
            throw std::invalid_argument("Invalid maximum WAL record size.");
        }

        const std::filesystem::path parent = path.parent_path();
        if (!parent.empty()) {
            std::filesystem::create_directories(parent);
        }

        file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ, nullptr, OPEN_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) {
            throw WalError(WindowsError("Opening WAL", GetLastError()));
        }
    }

    ~Impl() {
        if (file != INVALID_HANDLE_VALUE) {
            CloseHandle(file);
        }
    }

    void CheckHealthy() const {
        if (failed) {
            throw WalError(failure_message.empty()
                               ? "WAL is unavailable after an earlier I/O error."
                               : failure_message);
        }
        if (closed) {
            throw WalError("WAL is closed.");
        }
    }

    void Seek(std::uint64_t offset) {
        LARGE_INTEGER position{};
        position.QuadPart = static_cast<LONGLONG>(offset);
        if (!SetFilePointerEx(file, position, nullptr, FILE_BEGIN)) {
            throw WalError(WindowsError("Seeking WAL", GetLastError()));
        }
    }

    std::uint64_t FileSize() const {
        LARGE_INTEGER size{};
        if (!GetFileSizeEx(file, &size) || size.QuadPart < 0) {
            throw WalError(WindowsError("Reading WAL size", GetLastError()));
        }
        return static_cast<std::uint64_t>(size.QuadPart);
    }

    bool ReadExact(unsigned char* destination, std::size_t size) {
        std::size_t offset = 0;
        while (offset < size) {
            const DWORD requested = static_cast<DWORD>(
                std::min<std::size_t>(size - offset,
                                      std::numeric_limits<DWORD>::max()));
            DWORD received = 0;
            if (!ReadFile(file, destination + offset, requested, &received,
                          nullptr)) {
                throw WalError(WindowsError("Reading WAL", GetLastError()));
            }
            if (received == 0) {
                return false;
            }
            offset += received;
        }
        return true;
    }

    void WriteAll(const unsigned char* data, std::size_t size) {
        WriteAllTo(file, data, size);
    }

    static void WriteAllTo(HANDLE target, const unsigned char* data,
                           std::size_t size) {
        std::size_t offset = 0;
        while (offset < size) {
            const DWORD requested = static_cast<DWORD>(
                std::min<std::size_t>(size - offset,
                                      std::numeric_limits<DWORD>::max()));
            DWORD written = 0;
            if (!WriteFile(target, data + offset, requested, &written, nullptr)) {
                throw WalError(WindowsError("Writing WAL", GetLastError()));
            }
            if (written == 0) {
                throw WalError("Writing WAL made no progress.");
            }
            offset += written;
        }
    }

    HANDLE OpenExistingWal() const {
        const HANDLE opened =
            CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
                        FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                        FILE_ATTRIBUTE_NORMAL, nullptr);
        return opened;
    }

    void TruncateAt(std::uint64_t offset) {
        Seek(offset);
        if (!SetEndOfFile(file)) {
            throw WalError(WindowsError("Truncating WAL", GetLastError()));
        }
        if (!FlushFileBuffers(file)) {
            throw WalError(WindowsError("Syncing truncated WAL", GetLastError()));
        }
    }

    void SyncWorker() {
        std::unique_lock lock(mutex);
        while (!sync_condition.wait_for(
            lock, std::chrono::seconds{1}, [this] { return stopping; })) {
            if (!FlushFileBuffers(file)) {
                failed = true;
                failure_message =
                    WindowsError("Syncing WAL", GetLastError());
                stopping = true;
                sync_condition.notify_all();
                return;
            }
        }
    }

    std::filesystem::path path;
    WalSyncPolicy sync_policy;
    std::size_t max_record_size;
    HANDLE file{INVALID_HANDLE_VALUE};
    std::mutex mutex;
    std::mutex shutdown_mutex;
    std::condition_variable sync_condition;
    std::thread sync_thread;
    bool recovered{false};
    bool sync_started{false};
    bool stopping{false};
    bool failed{false};
    bool closed{false};
    std::string failure_message;
    std::uint64_t last_sequence{0};
};

WriteAheadLog::WriteAheadLog(std::filesystem::path path,
                             WalSyncPolicy sync_policy,
                             std::size_t max_record_size)
    : impl_(std::make_unique<Impl>(std::move(path), sync_policy,
                                   max_record_size)) {}

WriteAheadLog::~WriteAheadLog() {
    try {
        Shutdown();
    } catch (...) {
    }
}

WalRecoveryStats WriteAheadLog::Recover(
    const std::function<void(const WalRecord&)>& replay) {
    return Recover(0, replay);
}

WalRecoveryStats WriteAheadLog::Recover(
    std::uint64_t snapshot_sequence,
    const std::function<void(const WalRecord&)>& replay) {
    if (!replay) {
        throw std::invalid_argument("WAL recovery callback is required.");
    }

    const std::lock_guard lock(impl_->mutex);
    impl_->CheckHealthy();
    if (impl_->recovered) {
        throw std::logic_error("WAL recovery has already completed.");
    }

    WalRecoveryStats stats;
    const std::uint64_t file_size = impl_->FileSize();
    std::uint64_t position = 0;
    std::uint64_t legacy_sequence = 0;
    std::uint64_t previous_record_sequence = 0;
    std::uint64_t first_record_sequence = 0;
    bool saw_version_two_record = false;
    impl_->Seek(0);
    while (position < file_size) {
        const std::uint64_t record_start = position;
        if (file_size - position < kLegacyHeaderSize) {
            impl_->TruncateAt(record_start);
            stats.incomplete_trailing_record = true;
            break;
        }

        std::array<unsigned char, kLegacyHeaderSize> legacy_header{};
        if (!impl_->ReadExact(legacy_header.data(), legacy_header.size())) {
            impl_->TruncateAt(record_start);
            stats.incomplete_trailing_record = true;
            break;
        }

        const std::uint32_t record_size = ReadU32(legacy_header.data() + 4);
        const std::uint16_t version = ReadU16(legacy_header.data() + 8);
        if (version != kLegacyFormatVersion && version != kFormatVersion) {
            throw UnsupportedWalVersion("Unsupported WAL record version.");
        }
        const std::size_t header_size =
            version == kLegacyFormatVersion ? kLegacyHeaderSize : kHeaderSize;
        if (file_size - record_start < header_size) {
            impl_->TruncateAt(record_start);
            stats.incomplete_trailing_record = true;
            break;
        }
        const std::size_t minimum_record_size =
            version == kLegacyFormatVersion ? kMinimumLegacyRecordSize
                                            : kMinimumRecordSize;
        if (record_size < minimum_record_size ||
            record_size > impl_->max_record_size ||
            record_size < header_size + kChecksumSize) {
            throw WalError("Invalid or oversized WAL record length.");
        }
        if (record_size > file_size - record_start) {
            impl_->TruncateAt(record_start);
            stats.incomplete_trailing_record = true;
            break;
        }

        std::vector<unsigned char> bytes(record_size);
        std::copy(legacy_header.begin(), legacy_header.end(), bytes.begin());
        if (header_size > legacy_header.size() &&
            !impl_->ReadExact(bytes.data() + legacy_header.size(),
                              header_size - legacy_header.size())) {
            impl_->TruncateAt(record_start);
            stats.incomplete_trailing_record = true;
            break;
        }
        const std::size_t remaining = record_size - header_size;
        if (!impl_->ReadExact(bytes.data() + header_size, remaining)) {
            impl_->TruncateAt(record_start);
            stats.incomplete_trailing_record = true;
            break;
        }

        WalRecord record;
        try {
            record = Decode(bytes);
        } catch (const UnsupportedWalVersion&) {
            throw;
        } catch (const WalError&) {
            if (record_start + record_size != file_size) {
                throw WalError("Corrupt WAL record before the end of the log.");
            }
            impl_->TruncateAt(record_start);
            stats.corrupted_trailing_record = true;
            break;
        }

        if (version == kLegacyFormatVersion) {
            if (saw_version_two_record ||
                legacy_sequence == std::numeric_limits<std::uint64_t>::max()) {
                throw WalError("Invalid legacy WAL sequence ordering.");
            }
            record.sequence = ++legacy_sequence;
        } else {
            saw_version_two_record = true;
            if (previous_record_sequence != 0 &&
                (previous_record_sequence ==
                     std::numeric_limits<std::uint64_t>::max() ||
                 record.sequence != previous_record_sequence + 1)) {
                throw WalError("WAL sequence numbers are not increasing.");
            }
        }
        if (first_record_sequence == 0) {
            first_record_sequence = record.sequence;
            if ((snapshot_sequence == 0 && first_record_sequence != 1) ||
                (snapshot_sequence != 0 &&
                 snapshot_sequence !=
                     std::numeric_limits<std::uint64_t>::max() &&
                 first_record_sequence > snapshot_sequence + 1)) {
                throw WalError(
                    "WAL begins after the available recovery sequence.");
            }
        }
        previous_record_sequence = record.sequence;
        if (record.sequence > snapshot_sequence) {
            replay(record);
        }
        ++stats.records_processed;
        switch (record.operation) {
        case WalOperation::Set:
            ++stats.set_operations;
            break;
        case WalOperation::Delete:
            ++stats.delete_operations;
            break;
        case WalOperation::FlushDatabase:
            ++stats.flushdb_operations;
            break;
        }
        if (record.sequence > snapshot_sequence) {
            ++stats.records_replayed;
        } else {
            ++stats.records_skipped;
        }
        position += record_size;
    }

    impl_->Seek(impl_->FileSize());
    impl_->last_sequence =
        std::max(snapshot_sequence, previous_record_sequence);
    impl_->recovered = true;
    return stats;
}

void WriteAheadLog::StartSyncWorker() {
    const std::lock_guard lock(impl_->mutex);
    impl_->CheckHealthy();
    if (!impl_->recovered) {
        throw std::logic_error("WAL recovery must complete before syncing.");
    }
    if (impl_->sync_started) {
        return;
    }
    if (impl_->sync_policy == WalSyncPolicy::EverySecond) {
        impl_->sync_thread = std::thread(&Impl::SyncWorker, impl_.get());
    }
    impl_->sync_started = true;
}

std::uint64_t WriteAheadLog::Append(const WalRecord& record) {
    const std::lock_guard lock(impl_->mutex);
    impl_->CheckHealthy();
    if (!impl_->recovered || !impl_->sync_started) {
        throw std::logic_error("WAL must be recovered and started before append.");
    }
    if (impl_->last_sequence == std::numeric_limits<std::uint64_t>::max()) {
        throw WalError("WAL sequence number space is exhausted.");
    }

    WalRecord sequenced_record = record;
    sequenced_record.sequence = impl_->last_sequence + 1;
    const std::vector<unsigned char> bytes =
        Encode(sequenced_record, impl_->max_record_size);

    const std::uint64_t previous_size = impl_->FileSize();
    try {
        impl_->Seek(previous_size);
        impl_->WriteAll(bytes.data(), bytes.size());
        if (impl_->sync_policy == WalSyncPolicy::Always &&
            !FlushFileBuffers(impl_->file)) {
            throw WalError(WindowsError("Syncing WAL", GetLastError()));
        }
        impl_->last_sequence = sequenced_record.sequence;
    } catch (const std::exception& error) {
        impl_->failed = true;
        impl_->failure_message = error.what();
        try {
            impl_->TruncateAt(previous_size);
        } catch (const std::exception& rollback_error) {
            impl_->failure_message +=
                " WAL rollback failed: " + std::string(rollback_error.what());
        }
        throw WalError(impl_->failure_message);
    }
    return sequenced_record.sequence;
}

std::uint64_t WriteAheadLog::LastSequence() const {
    const std::lock_guard lock(impl_->mutex);
    return impl_->last_sequence;
}

void WriteAheadLog::PruneThrough(std::uint64_t sequence) {
    const std::lock_guard lock(impl_->mutex);
    impl_->CheckHealthy();
    if (!impl_->recovered || !impl_->sync_started) {
        throw std::logic_error("WAL must be recovered and started before pruning.");
    }
    if (sequence > impl_->last_sequence) {
        throw WalError("Cannot prune beyond the last WAL sequence.");
    }

    std::filesystem::path temporary_path = impl_->path;
    temporary_path += L".compact.tmp";

    std::uint64_t legacy_sequence = 0;
    std::uint64_t previous_sequence = 0;
    std::uint64_t position = 0;
    std::size_t retained_records = 0;
    bool saw_version_two_record = false;
    const std::uint64_t file_size = impl_->FileSize();
    impl_->Seek(0);
    ScopedHandle temporary_file(CreateFileW(
        temporary_path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ,
        nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (temporary_file.Get() == INVALID_HANDLE_VALUE) {
        throw WalError(WindowsError("Creating compacted WAL", GetLastError()));
    }
    try {
        while (position < file_size) {
            const std::uint64_t remaining_file_size = file_size - position;
            if (remaining_file_size < kLegacyHeaderSize) {
                throw WalError("Cannot compact an incomplete WAL record.");
            }

            std::array<unsigned char, kLegacyHeaderSize> header{};
            if (!impl_->ReadExact(header.data(), header.size())) {
                throw WalError("Cannot read WAL record while compacting.");
            }
            const std::uint16_t version = ReadU16(header.data() + 8);
            if (version != kLegacyFormatVersion && version != kFormatVersion) {
                throw UnsupportedWalVersion(
                    "Unsupported WAL record version during compaction.");
            }
            const std::uint32_t record_size = ReadU32(header.data() + 4);
            const std::size_t minimum_record_size =
                version == kLegacyFormatVersion
                    ? kMinimumLegacyRecordSize
                    : kMinimumRecordSize;
            if (record_size < minimum_record_size ||
                record_size > impl_->max_record_size ||
                record_size > remaining_file_size) {
                throw WalError("Invalid WAL record length during compaction.");
            }

            std::vector<unsigned char> bytes(record_size);
            std::copy(header.begin(), header.end(), bytes.begin());
            if (!impl_->ReadExact(bytes.data() + header.size(),
                                  record_size - header.size())) {
                throw WalError("Incomplete WAL record during compaction.");
            }
            WalRecord record = Decode(bytes);
            if (version == kLegacyFormatVersion) {
                if (saw_version_two_record ||
                    legacy_sequence ==
                        std::numeric_limits<std::uint64_t>::max()) {
                    throw WalError("Invalid legacy WAL sequence ordering.");
                }
                record.sequence = ++legacy_sequence;
            } else {
                saw_version_two_record = true;
                if (previous_sequence != 0 &&
                    (previous_sequence ==
                         std::numeric_limits<std::uint64_t>::max() ||
                     record.sequence != previous_sequence + 1)) {
                    throw WalError("WAL sequence numbers are not contiguous.");
                }
            }
            previous_sequence = record.sequence;

            if (record.sequence > sequence) {
                const std::vector<unsigned char> encoded =
                    Encode(record, impl_->max_record_size);
                Impl::WriteAllTo(temporary_file.Get(), encoded.data(),
                                 encoded.size());
                ++retained_records;
            }
            position += record_size;
        }

        if (retained_records == 0) {
            impl_->Seek(file_size);
            if (!CloseHandle(temporary_file.Release())) {
                throw WalError(
                    WindowsError("Closing empty compacted WAL",
                                 GetLastError()));
            }
            DeleteFileW(temporary_path.c_str());
            return;
        }
        if (!FlushFileBuffers(temporary_file.Get())) {
            throw WalError(
                WindowsError("Syncing compacted WAL", GetLastError()));
        }
    } catch (...) {
        const HANDLE failed_file = temporary_file.Release();
        if (failed_file != INVALID_HANDLE_VALUE) {
            CloseHandle(failed_file);
        }
        DeleteFileW(temporary_path.c_str());
        throw;
    }

    if (!CloseHandle(temporary_file.Release())) {
        DeleteFileW(temporary_path.c_str());
        throw WalError(WindowsError("Closing compacted WAL", GetLastError()));
    }
    if (!CloseHandle(impl_->file)) {
        DeleteFileW(temporary_path.c_str());
        throw WalError(WindowsError("Closing WAL for compaction", GetLastError()));
    }
    impl_->file = INVALID_HANDLE_VALUE;

    if (!ReplaceFileW(impl_->path.c_str(), temporary_path.c_str(), nullptr, 0,
                      nullptr, nullptr)) {
        const DWORD replace_error = GetLastError();
        impl_->file = impl_->OpenExistingWal();
        DeleteFileW(temporary_path.c_str());
        if (impl_->file == INVALID_HANDLE_VALUE) {
            impl_->failed = true;
            impl_->failure_message =
                WindowsError("Reopening WAL after failed compaction",
                             GetLastError());
            throw WalError(impl_->failure_message);
        }
        throw WalError(WindowsError("Replacing WAL during compaction",
                                    replace_error));
    }

    impl_->file = impl_->OpenExistingWal();
    if (impl_->file == INVALID_HANDLE_VALUE) {
        impl_->failed = true;
        impl_->failure_message =
            WindowsError("Reopening compacted WAL", GetLastError());
        throw WalError(impl_->failure_message);
    }
    impl_->last_sequence =
        std::max(impl_->last_sequence, previous_sequence);
}

void WriteAheadLog::Shutdown() {
    const std::lock_guard shutdown_lock(impl_->shutdown_mutex);
    {
        const std::lock_guard lock(impl_->mutex);
        if (impl_->closed) {
            return;
        }
        impl_->stopping = true;
    }
    impl_->sync_condition.notify_all();
    if (impl_->sync_thread.joinable()) {
        impl_->sync_thread.join();
    }

    std::string shutdown_error;
    {
        const std::lock_guard lock(impl_->mutex);
        if (impl_->file != INVALID_HANDLE_VALUE) {
            if (!FlushFileBuffers(impl_->file)) {
                shutdown_error = WindowsError("Syncing WAL during shutdown",
                                              GetLastError());
            }
            if (!CloseHandle(impl_->file) && shutdown_error.empty()) {
                shutdown_error = WindowsError("Closing WAL", GetLastError());
            }
            impl_->file = INVALID_HANDLE_VALUE;
        }
        impl_->closed = true;
        if (shutdown_error.empty() && impl_->failed) {
            shutdown_error = impl_->failure_message;
        }
    }
    if (!shutdown_error.empty()) {
        throw WalError(shutdown_error);
    }
}

}  // namespace miniredis::storage
