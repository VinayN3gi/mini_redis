#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "storage/storage_engine.h"

#include "storage/compaction.h"
#include "storage/sstable.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <fstream>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <utility>

namespace miniredis::storage {
namespace {

constexpr std::array<unsigned char, 4> kManifestMagic{'M', 'R', 'M', 'F'};
constexpr std::uint16_t kManifestVersion = 2;
constexpr std::uint16_t kLegacyManifestVersion = 1;
constexpr std::size_t kManifestHeaderSize = 36;
constexpr std::size_t kManifestChecksumSize = 4;
constexpr std::size_t kSSTableMinimumRecordSize = 33;
constexpr std::size_t kMaximumManifestSize = 64U * 1024U * 1024U;

struct TableDescriptor {
    SSTableMetadata metadata;
    std::uint8_t level{0};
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
    const std::uint16_t version = ReadU16(bytes.data() + 4);
    if (!std::equal(kManifestMagic.begin(), kManifestMagic.end(),
                    bytes.begin()) ||
        (version != kManifestVersion &&
         version != kLegacyManifestVersion) ||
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
    const std::size_t entry_fixed_size = version == kManifestVersion ? 35 : 34;
    const std::size_t available_body =
        bytes.size() - kManifestHeaderSize;
    if (manifest.clear_sequence > manifest.covered_sequence ||
        count > available_body / entry_fixed_size) {
        throw StorageError("Manifest table count exceeds file bounds.");
    }
    std::size_t cursor = 32;
    manifest.tables.reserve(static_cast<std::size_t>(count));
    std::set<std::uint64_t> ids;
    for (std::uint64_t index = 0; index < count; ++index) {
        if (cursor > bytes.size() - kManifestChecksumSize ||
            entry_fixed_size >
                bytes.size() - kManifestChecksumSize - cursor) {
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
        if (version == kManifestVersion) {
            descriptor.level = bytes[cursor++];
        }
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
            descriptor.level > 2 ||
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
        if (table.level > 2) {
            throw StorageError("SSTable level is outside the supported range.");
        }
        bytes.push_back(table.level);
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
        options_.maximum_record_size < kSSTableMinimumRecordSize ||
        options_.level0_file_threshold < 2 ||
        options_.max_compaction_input_files < 2 ||
        options_.compaction_interval.count() <= 0) {
        throw std::invalid_argument("Invalid storage engine configuration.");
    }
    try {
        std::filesystem::create_directories(options_.sstable_directory);
    } catch (const std::filesystem::filesystem_error& error) {
        throw StorageError(error.what());
    }
    LoadManifest();
    compaction_requested_ =
        options_.compaction_enabled &&
        !options_.defer_compaction_until_recovery;
    flush_thread_ = std::thread(&StorageEngine::FlushWorker, this);
    if (options_.compaction_enabled &&
        !options_.defer_compaction_until_recovery) {
        try {
            compaction_thread_ =
                std::thread(&StorageEngine::CompactionWorker, this);
        } catch (...) {
            {
                const std::lock_guard lock(mutex_);
                stopping_ = true;
            }
            flush_condition_.notify_all();
            if (flush_thread_.joinable()) {
                flush_thread_.join();
            }
            throw;
        }
    }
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
        CleanupUnreferencedFiles();
        return;
    }

    const auto load_candidate = [this](const std::filesystem::path& path) {
        Manifest manifest = ReadManifestFile(path);
        std::vector<SSTableEntry> tables;
        tables.reserve(manifest.tables.size());
        for (const TableDescriptor& descriptor : manifest.tables) {
            const std::filesystem::path table_path =
                options_.sstable_directory /
                std::filesystem::path(descriptor.file_name);
            auto reader = std::make_shared<SSTableReader>(
                table_path, options_.maximum_record_size);
            const SSTableMetadata& actual = reader->Metadata();
            if (actual.table_id != descriptor.metadata.table_id ||
                actual.minimum_sequence !=
                    descriptor.metadata.minimum_sequence ||
                actual.maximum_sequence !=
                    descriptor.metadata.maximum_sequence ||
                actual.record_count != descriptor.metadata.record_count) {
                throw StorageError(
                    "SSTable does not match its manifest entry.");
            }
            tables.push_back(SSTableEntry{std::move(reader), descriptor.level});
        }
        for (std::uint8_t level = 1; level <= 2; ++level) {
            std::vector<std::shared_ptr<SSTableReader>> level_tables;
            for (const SSTableEntry& table : tables) {
                if (table.level == level &&
                    table.reader->Metadata().record_count != 0) {
                    level_tables.push_back(table.reader);
                }
            }
            std::sort(level_tables.begin(), level_tables.end(),
                      [](const auto& left, const auto& right) {
                          return left->SmallestKey() < right->SmallestKey();
                      });
            for (std::size_t index = 1; index < level_tables.size(); ++index) {
                if (level_tables[index - 1]->LargestKey() >=
                    level_tables[index]->SmallestKey()) {
                    throw StorageError(
                        "Higher-level SSTable key ranges overlap.");
                }
            }
        }
        return std::make_pair(std::move(manifest), std::move(tables));
    };

    std::optional<std::pair<Manifest, std::vector<SSTableEntry>>> loaded;
    std::string primary_error;
    if (primary_exists) {
        try {
            loaded = load_candidate(primary);
        } catch (const StorageError& error) {
            primary_error = error.what();
        }
    }
    if (!loaded.has_value() && backup_exists) {
        try {
            loaded = load_candidate(backup);
        } catch (const StorageError& error) {
            if (primary_error.empty()) {
                primary_error = error.what();
            } else {
                primary_error += " Backup manifest: ";
                primary_error += error.what();
            }
        }
    }
    if (!loaded.has_value()) {
        throw StorageError(primary_error.empty()
                               ? "No valid SSTable manifest is available."
                               : "No valid SSTable manifest is available: " +
                                     primary_error);
    }

    manifest_sequence_ = loaded->first.covered_sequence;
    last_sequence_ = loaded->first.covered_sequence;
    clear_sequence_ = loaded->first.clear_sequence;
    sstables_ = std::move(loaded->second);
    std::uint64_t maximum_id = 0;
    for (const SSTableEntry& table : sstables_) {
        maximum_id = std::max(maximum_id, table.reader->Metadata().table_id);
    }
    if (maximum_id == std::numeric_limits<std::uint64_t>::max()) {
        throw StorageError("SSTable identifier space is exhausted.");
    }
    next_table_id_ = maximum_id + 1;
    CleanupUnreferencedFiles();
}

void StorageEngine::WriteManifestLocked() {
    Manifest manifest;
    manifest.covered_sequence = manifest_sequence_;
    manifest.clear_sequence = clear_sequence_;
    manifest.tables.reserve(sstables_.size());
    for (const SSTableEntry& entry : sstables_) {
        TableDescriptor descriptor;
        descriptor.metadata = entry.reader->Metadata();
        descriptor.level = entry.level;
        descriptor.file_name = entry.reader->Path().filename().string();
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

    const auto backup_temporary =
        options_.sstable_directory / L"MANIFEST.bak.tmp";
    TemporaryPathCleanup backup_cleanup(backup_temporary);
    try {
        const HANDLE backup_file =
            CreateFileW(backup_temporary.c_str(), GENERIC_WRITE, 0, nullptr,
                        CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (backup_file == INVALID_HANDLE_VALUE) {
            throw StorageError(
                WindowsError("Creating synchronized manifest backup",
                             GetLastError()));
        }
        std::string backup_failure;
        try {
            WriteAll(backup_file, bytes.data(), bytes.size());
            if (!FlushFileBuffers(backup_file)) {
                throw StorageError(
                    WindowsError("Syncing synchronized manifest backup",
                                 GetLastError()));
            }
        } catch (const std::exception& error) {
            backup_failure = error.what();
        }
        if (!CloseHandle(backup_file) && backup_failure.empty()) {
            backup_failure =
                WindowsError("Closing synchronized manifest backup",
                             GetLastError());
        }
        if (!backup_failure.empty()) {
            throw StorageError(backup_failure);
        }
        if (!MoveFileExW(backup_temporary.c_str(), backup.c_str(),
                         MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            throw StorageError(
                WindowsError("Updating synchronized manifest backup",
                             GetLastError()));
        }
        backup_cleanup.Release();
        CleanupObsoleteFilesLocked();
    } catch (const std::exception& error) {
        stats_.last_compaction_error =
            std::string("Manifest backup refresh failed: ") + error.what();
    }
}

void StorageEngine::CleanupUnreferencedFiles() {
    std::set<std::filesystem::path> referenced;
    for (const SSTableEntry& table : sstables_) {
        referenced.insert(table.reader->Path().lexically_normal());
    }
    for (const std::filesystem::path& manifest_path :
         {ManifestPath(options_.sstable_directory),
          ManifestBackupPath(options_.sstable_directory)}) {
        if (!FileExists(manifest_path)) {
            continue;
        }
        try {
            const Manifest manifest = ReadManifestFile(manifest_path);
            for (const TableDescriptor& table : manifest.tables) {
                referenced.insert(
                    (options_.sstable_directory / table.file_name)
                        .lexically_normal());
            }
        } catch (const StorageError&) {
        }
    }

    std::error_code iteration_error;
    for (std::filesystem::directory_iterator iterator(
             options_.sstable_directory, iteration_error),
         end;
         !iteration_error && iterator != end;
         iterator.increment(iteration_error)) {
        if (!iterator->is_regular_file(iteration_error)) {
            if (iteration_error) {
                break;
            }
            continue;
        }
        const std::filesystem::path path = iterator->path();
        const std::string extension = path.extension().string();
        const bool temporary_file = extension == ".tmp";
        const bool orphaned_table =
            extension == ".sst" &&
            referenced.find(path.lexically_normal()) == referenced.end();
        if (temporary_file || orphaned_table) {
            std::error_code remove_error;
            std::filesystem::remove(path, remove_error);
            if (remove_error) {
                throw StorageError("Unable to remove orphaned storage file: " +
                                   path.string() + ": " +
                                   remove_error.message());
            }
        }
    }
    if (iteration_error) {
        throw StorageError("Unable to scan SSTable directory: " +
                           iteration_error.message());
    }
}

void StorageEngine::CleanupObsoleteFilesLocked() {
    std::set<std::filesystem::path> referenced;
    for (const SSTableEntry& table : sstables_) {
        referenced.insert(table.reader->Path().lexically_normal());
    }
    const auto backup = ManifestBackupPath(options_.sstable_directory);
    if (FileExists(backup)) {
        try {
            const Manifest manifest = ReadManifestFile(backup);
            for (const TableDescriptor& table : manifest.tables) {
                referenced.insert(
                    (options_.sstable_directory / table.file_name)
                        .lexically_normal());
            }
        } catch (const StorageError&) {
        }
    }

    auto candidate = obsolete_file_candidates_.begin();
    while (candidate != obsolete_file_candidates_.end()) {
        const std::filesystem::path normalized = candidate->lexically_normal();
        if (referenced.find(normalized) != referenced.end()) {
            ++candidate;
            continue;
        }
        std::error_code size_error;
        const std::uint64_t size = std::filesystem::file_size(*candidate,
                                                               size_error);
        if (size_error && size_error != std::errc::no_such_file_or_directory) {
            stats_.last_compaction_error =
                "Unable to inspect obsolete SSTable: " + size_error.message();
            ++candidate;
            continue;
        }
        std::error_code remove_error;
        const bool removed = std::filesystem::remove(*candidate, remove_error);
        if (remove_error) {
            stats_.last_compaction_error =
                "Unable to remove obsolete SSTable: " +
                remove_error.message();
            ++candidate;
            continue;
        }
        if (removed) {
            stats_.bytes_reclaimed += size;
        }
        candidate = obsolete_file_candidates_.erase(candidate);
    }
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
    committed_snapshot_sequence_ = sequence;
    committed_snapshot_keys_.clear();
    for (const StorageRecord& record : active_memtable_.Records()) {
        if (record.snapshot_baseline) {
            committed_snapshot_keys_.insert(record.key);
        }
    }
    last_sequence_ = std::max(last_sequence_, sequence);
}

void StorageEngine::BeginSnapshot(std::uint64_t sequence,
                                  const std::vector<std::string>& keys) {
    std::set<std::string, std::less<>> pending_keys;
    pending_keys.insert(keys.begin(), keys.end());
    std::unique_lock lock(mutex_);
    compaction_condition_.wait(lock, [this] {
        return stopping_ || stopped_ || !compaction_running_;
    });
    if (stopping_ || stopped_) {
        throw StorageError("Storage engine is shutting down.");
    }
    if (snapshot_in_progress_) {
        throw StorageError("A storage snapshot is already in progress.");
    }
    pending_snapshot_sequence_ = sequence;
    pending_snapshot_keys_ = std::move(pending_keys);
    snapshot_in_progress_ = true;
}

void StorageEngine::CommitSnapshot() {
    const std::lock_guard lock(mutex_);
    if (!snapshot_in_progress_) {
        throw StorageError("No storage snapshot is in progress.");
    }
    committed_snapshot_sequence_ = pending_snapshot_sequence_;
    committed_snapshot_keys_.swap(pending_snapshot_keys_);
    pending_snapshot_keys_.clear();
    snapshot_in_progress_ = false;
    compaction_requested_ = options_.compaction_enabled;
    compaction_condition_.notify_all();
}

void StorageEngine::AbortSnapshot() {
    const std::lock_guard lock(mutex_);
    pending_snapshot_keys_.clear();
    snapshot_in_progress_ = false;
    compaction_requested_ = options_.compaction_enabled;
    compaction_condition_.notify_all();
}

void StorageEngine::StartCompaction() {
    if (!options_.compaction_enabled) {
        return;
    }
    const std::lock_guard lock(mutex_);
    if (stopping_ || stopped_) {
        throw StorageError("Storage engine is shutting down.");
    }
    if (compaction_thread_.joinable()) {
        return;
    }
    compaction_requested_ = true;
    compaction_thread_ = std::thread(&StorageEngine::CompactionWorker, this);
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
        consider(table->reader->Get(key), true);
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
    for (const SSTableEntry& table : sstables_) {
        for (const std::string& key : table.reader->Keys()) {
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

StorageStats StorageEngine::Stats() const {
    const std::lock_guard lock(mutex_);
    StorageStats result = stats_;
    result.total_sstable_count = sstables_.size();
    result.sstable_count_by_level.fill(0);
    result.total_sstable_disk_usage_bytes = 0;
    for (const SSTableEntry& table : sstables_) {
        if (table.level < result.sstable_count_by_level.size()) {
            ++result.sstable_count_by_level[table.level];
        }
    }

    std::error_code iteration_error;
    for (std::filesystem::directory_iterator iterator(
             options_.sstable_directory, iteration_error),
         end;
         !iteration_error && iterator != end;
         iterator.increment(iteration_error)) {
        if (iterator->path().extension() != ".sst") {
            continue;
        }
        std::error_code size_error;
        const std::uint64_t size =
            std::filesystem::file_size(iterator->path(), size_error);
        if (size_error) {
            throw StorageError("Unable to read SSTable size: " +
                               size_error.message());
        }
        if (size > std::numeric_limits<std::uint64_t>::max() -
                       result.total_sstable_disk_usage_bytes) {
            result.total_sstable_disk_usage_bytes =
                std::numeric_limits<std::uint64_t>::max();
        } else {
            result.total_sstable_disk_usage_bytes += size;
        }
    }
    if (iteration_error) {
        throw StorageError("Unable to scan SSTable directory: " +
                           iteration_error.message());
    }
    return result;
}

std::vector<CompactionTableInfo>
StorageEngine::CompactionTableInfoLocked() const {
    std::vector<CompactionTableInfo> tables;
    tables.reserve(sstables_.size());
    for (const SSTableEntry& entry : sstables_) {
        if (entry.reader->Metadata().record_count == 0) {
            continue;
        }
        std::error_code size_error;
        const std::uint64_t size =
            std::filesystem::file_size(entry.reader->Path(), size_error);
        if (size_error) {
            throw StorageError("Unable to read SSTable size: " +
                               size_error.message());
        }
        tables.push_back(CompactionTableInfo{
            entry.reader->Metadata().table_id, entry.level,
            entry.reader->SmallestKey(), entry.reader->LargestKey(),
            entry.reader->Metadata().maximum_sequence, size});
    }
    return tables;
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
            sstables_.push_back(SSTableEntry{std::move(reader), 0});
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
            compaction_requested_ = options_.compaction_enabled;
            capacity_condition_.notify_all();
            compaction_condition_.notify_one();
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

void StorageEngine::CompactionWorker() {
    std::unique_lock lock(mutex_);
    while (!stopping_) {
        compaction_condition_.wait_for(
            lock, options_.compaction_interval,
            [this] { return stopping_ || compaction_requested_; });
        if (stopping_) {
            break;
        }
        compaction_requested_ = false;
        lock.unlock();
        const bool completed = RunCompactionJob();
        lock.lock();
        if (completed && !stopping_) {
            try {
                const auto tables = CompactionTableInfoLocked();
                const LeveledCompactionOptions strategy_options{
                    options_.level0_file_threshold,
                    options_.level1_max_size_bytes,
                    options_.max_compaction_input_files};
                compaction_requested_ =
                    LeveledCompactionStrategy::Select(tables,
                                                      strategy_options)
                        .has_value();
            } catch (const std::exception& error) {
                ++stats_.compaction_failures;
                stats_.last_compaction_error = error.what();
            }
        } else {
            compaction_requested_ = false;
        }
    }
}

bool StorageEngine::CompactNow() {
    return RunCompactionJob();
}

bool StorageEngine::RunCompactionJob() {
    std::vector<SSTableEntry> inputs;
    std::vector<std::shared_ptr<SSTableReader>> untouched_readers;
    std::vector<StorageRecord> protected_records;
    std::set<std::string, std::less<>> snapshot_keys;
    std::uint64_t snapshot_sequence = 0;
    CompactionPlan plan;
    std::uint64_t output_table_id = 0;
    std::filesystem::path output_path;
    bool output_written = false;
    bool manifest_committed = false;
    try {
        {
            std::unique_lock lock(mutex_);
            if (stopping_ || stopped_ || compaction_running_ ||
                snapshot_in_progress_) {
                return false;
            }
            const auto table_info = CompactionTableInfoLocked();
            const LeveledCompactionOptions strategy_options{
                options_.level0_file_threshold,
                options_.level1_max_size_bytes,
                options_.max_compaction_input_files};
            const auto selected =
                LeveledCompactionStrategy::Select(table_info,
                                                  strategy_options);
            if (!selected.has_value()) {
                return false;
            }
            plan = *selected;
            std::set<std::uint64_t> selected_ids(plan.input_table_ids.begin(),
                                                 plan.input_table_ids.end());
            for (const SSTableEntry& table : sstables_) {
                const std::uint64_t table_id =
                    table.reader->Metadata().table_id;
                if (selected_ids.contains(table_id)) {
                    inputs.push_back(table);
                } else {
                    untouched_readers.push_back(table.reader);
                }
            }
            if (inputs.size() != selected_ids.size()) {
                throw StorageError(
                    "Compaction plan references a missing SSTable.");
            }
            if (next_table_id_ == std::numeric_limits<std::uint64_t>::max()) {
                throw StorageError("SSTable identifier space is exhausted.");
            }
            output_table_id = next_table_id_++;
            output_path = options_.sstable_directory /
                          (L"table-" + std::to_wstring(output_table_id) +
                           L".sst");
            while (FileExists(output_path)) {
                if (next_table_id_ ==
                    std::numeric_limits<std::uint64_t>::max()) {
                    throw StorageError(
                        "SSTable identifier space is exhausted.");
                }
                output_table_id = next_table_id_++;
                output_path =
                    options_.sstable_directory /
                    (L"table-" + std::to_wstring(output_table_id) + L".sst");
            }
            protected_records = active_memtable_.Records();
            snapshot_keys = committed_snapshot_keys_;
            snapshot_sequence = committed_snapshot_sequence_;
            if (flushing_memtable_) {
                const auto records = flushing_memtable_->Records();
                protected_records.insert(protected_records.end(),
                                         records.begin(), records.end());
            }
            for (const PendingTable& pending : immutable_memtables_) {
                const auto records = pending.memtable->Records();
                protected_records.insert(protected_records.end(),
                                         records.begin(), records.end());
            }
            compaction_running_ = true;
        }

        std::vector<StorageRecord> input_records;
        for (const SSTableEntry& table : inputs) {
            const auto records = table.reader->Records();
            input_records.insert(input_records.end(), records.begin(),
                                 records.end());
        }
        const auto has_older_version =
            [&untouched_readers, &protected_records, &snapshot_keys,
             snapshot_sequence](
                const StorageRecord& newest_record) {
                if (snapshot_sequence < newest_record.sequence &&
                    snapshot_keys.find(newest_record.key) !=
                        snapshot_keys.end()) {
                    return true;
                }
                for (const auto& reader : untouched_readers) {
                    const auto record = reader->Get(newest_record.key);
                    if (record.has_value() &&
                        record->sequence < newest_record.sequence) {
                        return true;
                    }
                }
                return std::any_of(
                    protected_records.begin(), protected_records.end(),
                    [&newest_record](const StorageRecord& record) {
                        return record.key == newest_record.key &&
                               record.sequence < newest_record.sequence;
                    });
            };
        const std::int64_t now_unix_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch())
                .count();
        CompactionMergeResult merge = Compaction::Merge(
            input_records, has_older_version,
            options_.tombstone_cleanup_enabled, now_unix_ms);

        std::shared_ptr<SSTableReader> output_reader;
        if (!merge.records.empty()) {
            const SSTableMetadata metadata = SSTable::Write(
                output_path, output_table_id, merge.records,
                options_.sstable_checksum_enabled,
                options_.maximum_record_size);
            output_written = true;
            output_reader = std::make_shared<SSTableReader>(
                output_path, options_.maximum_record_size);
            if (output_reader->Metadata().table_id != metadata.table_id ||
                output_reader->Metadata().record_count !=
                    metadata.record_count) {
                throw StorageError("Compaction output validation failed.");
            }
        }

        {
            std::unique_lock lock(mutex_);
            std::set<std::uint64_t> selected_ids(plan.input_table_ids.begin(),
                                                 plan.input_table_ids.end());
            std::vector<SSTableEntry> previous_tables = sstables_;
            const std::uint64_t previous_sequence = manifest_sequence_;
            for (const SSTableEntry& table : inputs) {
                obsolete_file_candidates_.push_back(table.reader->Path());
            }
            sstables_.erase(
                std::remove_if(
                    sstables_.begin(), sstables_.end(),
                    [&selected_ids](const SSTableEntry& table) {
                        return selected_ids.contains(
                            table.reader->Metadata().table_id);
                    }),
                sstables_.end());
            if (output_reader) {
                sstables_.push_back(
                    SSTableEntry{std::move(output_reader), plan.target_level});
            }
            manifest_sequence_ =
                std::max(manifest_sequence_, clear_sequence_);
            try {
                WriteManifestLocked();
                manifest_committed = true;
            } catch (...) {
                sstables_ = std::move(previous_tables);
                manifest_sequence_ = previous_sequence;
                throw;
            }
            stats_.compaction_jobs_completed++;
            stats_.records_processed += merge.records_processed;
            stats_.records_discarded += merge.records_discarded;
            stats_.tombstones_retained += merge.tombstones_retained;
            stats_.tombstones_removed += merge.tombstones_removed;
            compaction_running_ = false;
            compaction_condition_.notify_all();
        }
        return true;
    } catch (const std::exception& error) {
        if (output_written && !manifest_committed) {
            DeleteFileW(output_path.c_str());
        }
        RecordCompactionFailure(error.what());
        return false;
    } catch (...) {
        if (output_written && !manifest_committed) {
            DeleteFileW(output_path.c_str());
        }
        RecordCompactionFailure("Unknown compaction failure.");
        return false;
    }
}

void StorageEngine::RecordCompactionFailure(std::string message) {
    const std::lock_guard lock(mutex_);
    compaction_running_ = false;
    ++stats_.compaction_failures;
    stats_.last_compaction_error = std::move(message);
    compaction_condition_.notify_all();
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
    compaction_condition_.notify_all();
    capacity_condition_.notify_all();
    if (compaction_thread_.joinable()) {
        compaction_thread_.join();
    }
    {
        std::unique_lock lock(mutex_);
        compaction_condition_.wait(
            lock, [this] { return !compaction_running_; });
    }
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
