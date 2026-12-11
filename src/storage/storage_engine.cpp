#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "storage/storage_engine.h"

#include "storage/sstable.h"

#include <algorithm>
#include <array>
#include <fstream>
#include <limits>
#include <set>
#include <utility>

namespace miniredis::storage {
namespace {

constexpr std::array<unsigned char, 4> kManifestMagic{'M', 'R', 'M', 'F'};
constexpr std::uint16_t kManifestVersion = 1;
constexpr std::size_t kManifestHeaderSize = 36;
constexpr std::size_t kManifestChecksumSize = 4;
constexpr std::size_t kSSTableMinimumRecordSize = 33;
constexpr std::size_t kMaximumManifestSize = 64U * 1024U * 1024U;

struct TableDescriptor {
    SSTableMetadata metadata;
    std::string file_name;
};

struct Manifest {
    std::uint64_t covered_sequence{0};
    std::uint64_t clear_sequence{0};
    std::vector<TableDescriptor> tables;
};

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

void WriteAll(HANDLE file, const unsigned char* data, std::size_t size) {
    std::size_t offset = 0;
    while (offset < size) {
        const DWORD requested = static_cast<DWORD>(
            std::min<std::size_t>(size - offset,
                                  std::numeric_limits<DWORD>::max()));
        DWORD written = 0;
        if (!WriteFile(file, data + offset, requested, &written, nullptr)) {
            throw StorageError(
                WindowsError("Writing SSTable manifest", GetLastError()));
        }
        if (written == 0) {
            throw StorageError("Writing SSTable manifest made no progress.");
        }
        offset += written;
    }
}

bool FileExists(const std::filesystem::path& path) {
    const DWORD attributes = GetFileAttributesW(path.c_str());
    if (attributes != INVALID_FILE_ATTRIBUTES) {
        return true;
    }
    const DWORD error = GetLastError();
    if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) {
        return false;
    }
    throw StorageError(WindowsError("Checking manifest path", error));
}

std::filesystem::path ManifestPath(const std::filesystem::path& directory) {
    return directory / L"MANIFEST";
}

std::filesystem::path ManifestBackupPath(
    const std::filesystem::path& directory) {
    return directory / L"MANIFEST.bak";
}

std::filesystem::path ManifestTemporaryPath(
    const std::filesystem::path& directory) {
    return directory / L"MANIFEST.tmp";
}

Manifest ReadManifestFile(const std::filesystem::path& path) {
    std::error_code file_error;
    const std::uint64_t file_size = std::filesystem::file_size(path, file_error);
    if (file_error || file_size < kManifestHeaderSize ||
        file_size > kMaximumManifestSize) {
        throw StorageError("Manifest size is invalid.");
    }

    std::ifstream input(path, std::ios::binary);
    if (!input) {
        throw StorageError("Unable to open manifest: " + path.string());
    }
    std::vector<unsigned char> bytes(static_cast<std::size_t>(file_size));
    input.read(reinterpret_cast<char*>(bytes.data()),
               static_cast<std::streamsize>(bytes.size()));
    if (input.gcount() != static_cast<std::streamsize>(bytes.size())) {
        throw StorageError("Manifest is truncated.");
    }
    if (!std::equal(kManifestMagic.begin(), kManifestMagic.end(),
                    bytes.begin()) ||
        ReadU16(bytes.data() + 4) != kManifestVersion ||
        ReadU16(bytes.data() + 6) != kManifestHeaderSize) {
        throw StorageError("Manifest header is invalid.");
    }
    if (ReadU32(bytes.data() + bytes.size() - kManifestChecksumSize) !=
        Crc32(bytes.data(), bytes.size() - kManifestChecksumSize)) {
        throw StorageError("Manifest checksum mismatch.");
    }

    Manifest manifest;
    manifest.covered_sequence = ReadU64(bytes.data() + 8);
    manifest.clear_sequence = ReadU64(bytes.data() + 16);
    const std::uint64_t count = ReadU64(bytes.data() + 24);
    if (count > (bytes.size() - kManifestHeaderSize) / 34) {
        throw StorageError("Manifest table count exceeds file bounds.");
    }
    std::size_t cursor = 32;
    manifest.tables.reserve(static_cast<std::size_t>(count));
    std::set<std::uint64_t> ids;
    for (std::uint64_t index = 0; index < count; ++index) {
        constexpr std::size_t kEntryFixedSize = 34;
        if (cursor > bytes.size() - kManifestChecksumSize ||
            kEntryFixedSize > bytes.size() - kManifestChecksumSize - cursor) {
            throw StorageError("Manifest table entry is truncated.");
        }
        TableDescriptor descriptor;
        descriptor.metadata.table_id = ReadU64(bytes.data() + cursor);
        cursor += 8;
        descriptor.metadata.minimum_sequence = ReadU64(bytes.data() + cursor);
        cursor += 8;
        descriptor.metadata.maximum_sequence = ReadU64(bytes.data() + cursor);
        cursor += 8;
        descriptor.metadata.record_count = ReadU64(bytes.data() + cursor);
        cursor += 8;
        const std::uint16_t name_size = ReadU16(bytes.data() + cursor);
        cursor += 2;
        if (name_size == 0 ||
            name_size > bytes.size() - kManifestChecksumSize - cursor) {
            throw StorageError("Manifest table filename length is invalid.");
        }
        descriptor.file_name.assign(
            reinterpret_cast<const char*>(bytes.data() + cursor), name_size);
        cursor += name_size;
        if (std::filesystem::path(descriptor.file_name).filename().string() !=
                descriptor.file_name ||
            descriptor.file_name.find_first_of("/\\") != std::string::npos ||
            descriptor.metadata.table_id == 0 ||
            !ids.insert(descriptor.metadata.table_id).second ||
            descriptor.metadata.maximum_sequence >
                manifest.covered_sequence) {
            throw StorageError("Manifest table metadata is invalid.");
        }
        manifest.tables.push_back(std::move(descriptor));
    }
    if (cursor != bytes.size() - kManifestChecksumSize) {
        throw StorageError("Manifest contains trailing bytes.");
    }
    return manifest;
}

std::vector<unsigned char> EncodeManifest(const Manifest& manifest) {
    if (manifest.tables.size() > std::numeric_limits<std::uint64_t>::max()) {
        throw StorageError("Manifest contains too many SSTables.");
    }
    std::vector<unsigned char> bytes;
    bytes.insert(bytes.end(), kManifestMagic.begin(), kManifestMagic.end());
    AppendU16(bytes, kManifestVersion);
    AppendU16(bytes, static_cast<std::uint16_t>(kManifestHeaderSize));
    AppendU64(bytes, manifest.covered_sequence);
    AppendU64(bytes, manifest.clear_sequence);
    AppendU64(bytes, manifest.tables.size());
    for (const TableDescriptor& table : manifest.tables) {
        if (table.file_name.empty() ||
            table.file_name.size() > std::numeric_limits<std::uint16_t>::max()) {
            throw StorageError("SSTable filename exceeds the manifest limit.");
        }
        AppendU64(bytes, table.metadata.table_id);
        AppendU64(bytes, table.metadata.minimum_sequence);
        AppendU64(bytes, table.metadata.maximum_sequence);
        AppendU64(bytes, table.metadata.record_count);
        AppendU16(bytes, static_cast<std::uint16_t>(table.file_name.size()));
        bytes.insert(bytes.end(), table.file_name.begin(),
                     table.file_name.end());
        if (bytes.size() >
            kMaximumManifestSize - kManifestChecksumSize) {
            throw StorageError("Manifest exceeds the supported size.");
        }
    }
    AppendU32(bytes, Crc32(bytes.data(), bytes.size()));
    return bytes;
}

class TemporaryPathCleanup {
public:
    explicit TemporaryPathCleanup(std::filesystem::path path)
        : path_(std::move(path)) {}

    ~TemporaryPathCleanup() {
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

}  // namespace

StorageEngine::StorageEngine(StorageEngineOptions options)
    : options_(std::move(options)) {
    if (options_.sstable_directory.empty() || options_.memtable_max_bytes == 0 ||
        options_.max_immutable_memtables == 0 ||
        options_.sstable_block_size_bytes == 0 ||
        options_.maximum_record_size < kSSTableMinimumRecordSize) {
        throw std::invalid_argument("Invalid storage engine configuration.");
    }
    try {
        std::filesystem::create_directories(options_.sstable_directory);
    } catch (const std::filesystem::filesystem_error& error) {
        throw StorageError(error.what());
    }
    LoadManifest();
    flush_thread_ = std::thread(&StorageEngine::FlushWorker, this);
}

StorageEngine::~StorageEngine() {
    try {
        Shutdown();
    } catch (...) {
    }
}

void StorageEngine::LoadManifest() {
    const auto primary = ManifestPath(options_.sstable_directory);
    const auto backup = ManifestBackupPath(options_.sstable_directory);
    const bool primary_exists = FileExists(primary);
    const bool backup_exists = FileExists(backup);
    if (!primary_exists && !backup_exists) {
        return;
    }

    Manifest manifest;
    bool loaded = false;
    if (primary_exists) {
        try {
            manifest = ReadManifestFile(primary);
            loaded = true;
        } catch (const StorageError&) {
            if (!backup_exists) {
                throw;
            }
        }
    }
    if (!loaded && backup_exists) {
        manifest = ReadManifestFile(backup);
        loaded = true;
    }
    if (!loaded) {
        throw StorageError("No valid SSTable manifest is available.");
    }

    manifest_sequence_ = manifest.covered_sequence;
    last_sequence_ = manifest.covered_sequence;
    clear_sequence_ = manifest.clear_sequence;
    std::uint64_t maximum_id = 0;
    for (const TableDescriptor& descriptor : manifest.tables) {
        const std::filesystem::path table_path =
            options_.sstable_directory /
            std::filesystem::path(descriptor.file_name);
        auto reader = std::make_shared<SSTableReader>(
            table_path, options_.maximum_record_size);
        const SSTableMetadata& actual = reader->Metadata();
        if (actual.table_id != descriptor.metadata.table_id ||
            actual.minimum_sequence != descriptor.metadata.minimum_sequence ||
            actual.maximum_sequence != descriptor.metadata.maximum_sequence ||
            actual.record_count != descriptor.metadata.record_count) {
            throw StorageError("SSTable does not match its manifest entry.");
        }
        maximum_id = std::max(maximum_id, actual.table_id);
        sstables_.push_back(std::move(reader));
    }
    if (maximum_id == std::numeric_limits<std::uint64_t>::max()) {
        throw StorageError("SSTable identifier space is exhausted.");
    }
    next_table_id_ = maximum_id + 1;
}

void StorageEngine::WriteManifestLocked() {
    Manifest manifest;
    manifest.covered_sequence = manifest_sequence_;
    manifest.clear_sequence = clear_sequence_;
    manifest.tables.reserve(sstables_.size());
    for (const auto& reader : sstables_) {
        TableDescriptor descriptor;
        descriptor.metadata = reader->Metadata();
        descriptor.file_name = reader->Path().filename().string();
        manifest.tables.push_back(std::move(descriptor));
    }
    const std::vector<unsigned char> bytes = EncodeManifest(manifest);
    const auto temporary = ManifestTemporaryPath(options_.sstable_directory);
    const auto primary = ManifestPath(options_.sstable_directory);
    const auto backup = ManifestBackupPath(options_.sstable_directory);
    TemporaryPathCleanup cleanup(temporary);
    const HANDLE file =
        CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                    FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        throw StorageError(
            WindowsError("Creating SSTable manifest", GetLastError()));
    }
    std::string failure;
    try {
        WriteAll(file, bytes.data(), bytes.size());
        if (!FlushFileBuffers(file)) {
            throw StorageError(
                WindowsError("Syncing SSTable manifest", GetLastError()));
        }
    } catch (const std::exception& error) {
        failure = error.what();
    }
    if (!CloseHandle(file) && failure.empty()) {
        failure = WindowsError("Closing SSTable manifest", GetLastError());
    }
    if (!failure.empty()) {
        throw StorageError(failure);
    }

    if (FileExists(primary)) {
        if (FileExists(backup) && !DeleteFileW(backup.c_str())) {
            throw StorageError(
                WindowsError("Removing previous manifest backup",
                             GetLastError()));
        }
        if (!ReplaceFileW(primary.c_str(), temporary.c_str(), backup.c_str(), 0,
                          nullptr, nullptr)) {
            throw StorageError(
                WindowsError("Replacing SSTable manifest", GetLastError()));
        }
    } else if (!MoveFileExW(temporary.c_str(), primary.c_str(),
                            MOVEFILE_REPLACE_EXISTING |
                                MOVEFILE_WRITE_THROUGH)) {
        throw StorageError(
            WindowsError("Installing SSTable manifest", GetLastError()));
    }
    cleanup.Release();
}

void StorageEngine::RotateActiveLocked(std::unique_lock<std::mutex>& lock) {
    if (active_memtable_.Empty()) {
        return;
    }
    capacity_condition_.wait(lock, [this] {
        return stopping_ || flush_error_ ||
               (immutable_memtables_.size() +
                    (flushing_memtable_ ? 1U : 0U) <
                options_.max_immutable_memtables);
    });
    if (flush_error_) {
        std::rethrow_exception(flush_error_);
    }
    if (stopping_) {
        throw StorageError("Storage engine is shutting down.");
    }
    const std::uint64_t covered_sequence = last_sequence_;
    auto records = active_memtable_.Freeze();
    auto immutable = std::make_shared<const ImmutableMemtable>(
        std::move(records), covered_sequence);
    immutable_memtables_.push_back(
        PendingTable{std::move(immutable), next_table_id_++});
    flush_condition_.notify_one();
}

void StorageEngine::Apply(const StorageRecord& record) {
    if (record.sequence == 0 ||
        (record.tombstone &&
         (!record.value.empty() || record.expiration_unix_ms.has_value()))) {
        throw StorageError("Invalid storage mutation.");
    }
    std::unique_lock lock(mutex_);
    if (stopping_ || stopped_) {
        throw StorageError("Storage engine is shut down.");
    }
    if (flush_error_) {
        std::rethrow_exception(flush_error_);
    }
    if (record.sequence <= last_sequence_) {
        throw StorageError("Storage mutation sequence is not increasing.");
    }
    if (active_memtable_.ApproximateMemoryUsage() >=
        options_.memtable_max_bytes) {
        RotateActiveLocked(lock);
    }
    active_memtable_.Put(record);
    last_sequence_ = record.sequence;
    if (active_memtable_.ApproximateMemoryUsage() >=
            options_.memtable_max_bytes &&
        immutable_memtables_.size() +
                (flushing_memtable_ ? 1U : 0U) <
            options_.max_immutable_memtables) {
        RotateActiveLocked(lock);
    }
}

void StorageEngine::ApplyFlush(std::uint64_t sequence) {
    std::unique_lock lock(mutex_);
    if (stopping_ || stopped_) {
        throw StorageError("Storage engine is shut down.");
    }
    if (flush_error_) {
        std::rethrow_exception(flush_error_);
    }
    if (sequence == 0 || sequence <= last_sequence_) {
        throw StorageError("Storage flush sequence is not increasing.");
    }
    clear_sequence_ = sequence;
    active_memtable_.Clear();
    last_sequence_ = sequence;
    flush_condition_.notify_one();
}

void StorageEngine::LoadSnapshotRecord(const StorageRecord& record) {
    if (record.sequence == 0 || record.tombstone) {
        throw StorageError("Invalid snapshot record for storage engine.");
    }
    std::lock_guard lock(mutex_);
    StorageRecord baseline = record;
    baseline.snapshot_baseline = true;
    active_memtable_.Put(std::move(baseline));
}

void StorageEngine::SetSnapshotSequence(std::uint64_t sequence) {
    std::lock_guard lock(mutex_);
    snapshot_sequence_ = sequence;
    last_sequence_ = std::max(last_sequence_, sequence);
}

bool StorageEngine::IsVisible(const StorageRecord& record,
                              bool from_sstable) const {
    static_cast<void>(from_sstable);
    if (record.sequence < snapshot_sequence_) {
        return false;
    }
    if (record.sequence == snapshot_sequence_ &&
        !record.snapshot_baseline) {
        return false;
    }
    if (record.sequence <= clear_sequence_) {
        return false;
    }
    return true;
}

std::optional<StorageRecord> StorageEngine::GetLocked(
    std::string_view key) const {
    std::optional<StorageRecord> latest;
    const auto consider = [&latest, this](std::optional<StorageRecord> record,
                                          bool from_sstable) {
        if (!record.has_value() || !IsVisible(*record, from_sstable)) {
            return;
        }
        if (!latest.has_value() || record->sequence > latest->sequence) {
            latest = std::move(record);
        }
    };

    consider(active_memtable_.Get(key), false);
    if (flushing_memtable_) {
        consider(flushing_memtable_->Get(key), false);
    }
    for (auto immutable = immutable_memtables_.rbegin();
         immutable != immutable_memtables_.rend(); ++immutable) {
        consider(immutable->memtable->Get(key), false);
    }
    for (auto table = sstables_.rbegin(); table != sstables_.rend(); ++table) {
        consider((*table)->Get(key), true);
    }

    if (!latest.has_value() || latest->tombstone) {
        return std::nullopt;
    }
    if (latest->expiration_unix_ms.has_value()) {
        const std::int64_t now_unix_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch())
                .count();
        if (*latest->expiration_unix_ms <= now_unix_ms) {
            return std::nullopt;
        }
    }
    return latest;
}

std::optional<StorageRecord> StorageEngine::Get(std::string_view key) const {
    const std::lock_guard lock(mutex_);
    return GetLocked(key);
}

std::vector<StorageRecord> StorageEngine::Entries() const {
    const std::lock_guard lock(mutex_);
    std::set<std::string, std::less<>> keys;
    for (const StorageRecord& record : active_memtable_.Records()) {
        keys.insert(record.key);
    }
    if (flushing_memtable_) {
        for (const StorageRecord& record : flushing_memtable_->Records()) {
            keys.insert(record.key);
        }
    }
    for (const PendingTable& pending : immutable_memtables_) {
        for (const StorageRecord& record : pending.memtable->Records()) {
            keys.insert(record.key);
        }
    }
    for (const auto& table : sstables_) {
        for (const std::string& key : table->Keys()) {
            keys.insert(key);
        }
    }

    std::vector<StorageRecord> records;
    records.reserve(keys.size());
    for (const std::string& key : keys) {
        auto record = GetLocked(key);
        if (record.has_value()) {
            records.push_back(std::move(*record));
        }
    }
    return records;
}

std::uint64_t StorageEngine::ManifestSequence() const {
    const std::lock_guard lock(mutex_);
    return manifest_sequence_;
}

std::size_t StorageEngine::SSTableCount() const {
    const std::lock_guard lock(mutex_);
    return sstables_.size();
}

void StorageEngine::FlushWorker() {
    std::unique_lock lock(mutex_);
    while (true) {
        flush_condition_.wait(lock, [this] {
            return stopping_ || !immutable_memtables_.empty();
        });
        if (immutable_memtables_.empty()) {
            if (stopping_) {
                break;
            }
            continue;
        }

        PendingTable pending = immutable_memtables_.front();
        immutable_memtables_.pop_front();
        flushing_memtable_ = pending.memtable;
        lock.unlock();

        try {
            const std::vector<StorageRecord> records =
                pending.memtable->Records();
            std::uint64_t table_id = pending.table_id;
            std::filesystem::path table_path;
            while (true) {
                table_path = options_.sstable_directory /
                             (L"table-" + std::to_wstring(table_id) + L".sst");
                if (!FileExists(table_path)) {
                    break;
                }
                if (table_id == std::numeric_limits<std::uint64_t>::max()) {
                    throw StorageError("SSTable identifier space is exhausted.");
                }
                ++table_id;
            }
            const SSTableMetadata metadata = SSTable::Write(
                table_path, table_id, records,
                options_.sstable_checksum_enabled,
                options_.maximum_record_size);
            auto reader = std::make_shared<SSTableReader>(
                table_path, options_.maximum_record_size);
            if (reader->Metadata().table_id != metadata.table_id) {
                throw StorageError("New SSTable failed metadata validation.");
            }

            lock.lock();
            sstables_.push_back(std::move(reader));
            const std::uint64_t old_manifest_sequence = manifest_sequence_;
            manifest_sequence_ =
                std::max(manifest_sequence_, pending.memtable->CoveredSequence());
            manifest_sequence_ = std::max(manifest_sequence_, clear_sequence_);
            try {
                WriteManifestLocked();
            } catch (...) {
                manifest_sequence_ = old_manifest_sequence;
                sstables_.pop_back();
                throw;
            }
            if (table_id >= next_table_id_ &&
                table_id != std::numeric_limits<std::uint64_t>::max()) {
                next_table_id_ = table_id + 1;
            }
            flushing_memtable_.reset();
            capacity_condition_.notify_all();
            continue;
        } catch (...) {
            if (!lock.owns_lock()) {
                lock.lock();
            }
            immutable_memtables_.push_front(std::move(pending));
            flushing_memtable_.reset();
            flush_error_ = std::current_exception();
            capacity_condition_.notify_all();
            flush_condition_.notify_all();
            return;
        }
    }
    stopped_ = true;
    capacity_condition_.notify_all();
}

void StorageEngine::Shutdown() {
    {
        const std::lock_guard lock(mutex_);
        if (stopped_) {
            if (flush_error_) {
                std::rethrow_exception(flush_error_);
            }
            return;
        }
        stopping_ = true;
    }
    flush_condition_.notify_all();
    capacity_condition_.notify_all();
    if (flush_thread_.joinable()) {
        flush_thread_.join();
    }
    std::exception_ptr failure;
    {
        const std::lock_guard lock(mutex_);
        failure = flush_error_;
        stopped_ = true;
    }
    if (failure) {
        std::rethrow_exception(failure);
    }
}

}  // namespace miniredis::storage
