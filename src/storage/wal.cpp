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
constexpr std::uint16_t kFormatVersion = 1;
constexpr std::size_t kHeaderSize = 12;
constexpr std::size_t kChecksumSize = 4;
constexpr std::size_t kMinimumRecordSize = kHeaderSize + kChecksumSize;

std::string WindowsError(const char* operation, DWORD error) {
    return std::string(operation) + " failed with Windows error " +
           std::to_string(error) + ".";
}

class UnsupportedWalVersion : public WalError {
public:
    using WalError::WalError;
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
    std::vector<unsigned char> bytes;
    bytes.insert(bytes.end(), kMagic.begin(), kMagic.end());
    AppendU32(bytes, 0);
    AppendU16(bytes, kFormatVersion);
    bytes.push_back(static_cast<unsigned char>(record.operation));

    const bool has_expiration = record.expiration_unix_ms.has_value();
    bytes.push_back(has_expiration ? 1U : 0U);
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
    if (bytes.size() < kMinimumRecordSize ||
        !std::equal(kMagic.begin(), kMagic.end(), bytes.begin())) {
        throw WalError("Invalid WAL record header.");
    }
    if (ReadU16(bytes.data() + 8) != kFormatVersion) {
        throw UnsupportedWalVersion("Unsupported WAL record version.");
    }
    if (ReadU32(bytes.data() + bytes.size() - kChecksumSize) !=
        Crc32(bytes.data(), bytes.size() - kChecksumSize)) {
        throw WalError("WAL record checksum mismatch.");
    }

    const auto operation = static_cast<WalOperation>(bytes[10]);
    const unsigned char flags = bytes[11];
    std::size_t cursor = kHeaderSize;
    WalRecord record;
    record.operation = operation;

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
        if (flags != 0 || bytes.size() != kMinimumRecordSize) {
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
        std::size_t offset = 0;
        while (offset < size) {
            const DWORD requested = static_cast<DWORD>(
                std::min<std::size_t>(size - offset,
                                      std::numeric_limits<DWORD>::max()));
            DWORD written = 0;
            if (!WriteFile(file, data + offset, requested, &written, nullptr) ||
                written == 0) {
                throw WalError(WindowsError("Writing WAL", GetLastError()));
            }
            offset += written;
        }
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
    impl_->Seek(0);
    while (position < file_size) {
        const std::uint64_t record_start = position;
        if (file_size - position < kHeaderSize) {
            impl_->TruncateAt(record_start);
            stats.incomplete_trailing_record = true;
            break;
        }

        std::array<unsigned char, kHeaderSize> header{};
        if (!impl_->ReadExact(header.data(), header.size())) {
            impl_->TruncateAt(record_start);
            stats.incomplete_trailing_record = true;
            break;
        }

        const std::uint32_t record_size = ReadU32(header.data() + 4);
        if (record_size < kMinimumRecordSize ||
            record_size > impl_->max_record_size) {
            throw WalError("Invalid or oversized WAL record length.");
        }
        if (record_size > file_size - record_start) {
            impl_->TruncateAt(record_start);
            stats.incomplete_trailing_record = true;
            break;
        }

        std::vector<unsigned char> bytes(record_size);
        std::copy(header.begin(), header.end(), bytes.begin());
        const std::size_t remaining = record_size - header.size();
        if (!impl_->ReadExact(bytes.data() + header.size(), remaining)) {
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

        replay(record);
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
        position += record_size;
    }

    impl_->Seek(impl_->FileSize());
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

void WriteAheadLog::Append(const WalRecord& record) {
    const std::vector<unsigned char> bytes =
        Encode(record, impl_->max_record_size);
    const std::lock_guard lock(impl_->mutex);
    impl_->CheckHealthy();
    if (!impl_->recovered || !impl_->sync_started) {
        throw std::logic_error("WAL must be recovered and started before append.");
    }

    const std::uint64_t previous_size = impl_->FileSize();
    try {
        impl_->Seek(previous_size);
        impl_->WriteAll(bytes.data(), bytes.size());
        if (impl_->sync_policy == WalSyncPolicy::Always &&
            !FlushFileBuffers(impl_->file)) {
            throw WalError(WindowsError("Syncing WAL", GetLastError()));
        }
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
