#include "database/database.h"

#include <iostream>
#include <limits>
#include <stdexcept>
#include <utility>
#include <vector>

namespace miniredis::database {
namespace {

storage::StorageEngineOptions DeferCompactionUntilRecovery(
    storage::StorageEngineOptions options) {
    options.defer_compaction_until_recovery = true;
    return options;
}

}  // namespace

Database::Database(std::chrono::milliseconds cleanup_interval,
                   std::unique_ptr<storage::WriteAheadLog> wal,
                   std::unique_ptr<storage::SnapshotStore> snapshots,
                   bool periodic_snapshots_enabled,
                   std::chrono::seconds snapshot_interval,
                   bool snapshot_on_shutdown,
                   SnapshotErrorHandler snapshot_error_handler,
                   storage::StorageEngineOptions storage_options)
    : cleanup_interval_(cleanup_interval),
      engine_(
          DeferCompactionUntilRecovery(std::move(storage_options))),
      wal_(std::move(wal)),
      snapshots_(std::move(snapshots)),
      periodic_snapshots_enabled_(periodic_snapshots_enabled),
      snapshot_interval_(snapshot_interval),
      snapshot_on_shutdown_(snapshot_on_shutdown),
      snapshot_error_handler_(std::move(snapshot_error_handler)) {
    if (cleanup_interval_.count() <= 0) {
        throw std::invalid_argument("Cleanup interval must be positive.");
    }
    if (periodic_snapshots_enabled_ && snapshot_interval_.count() <= 0) {
        throw std::invalid_argument("Snapshot interval must be positive.");
    }
    if ((periodic_snapshots_enabled_ || snapshot_on_shutdown_) && !snapshots_) {
        throw std::invalid_argument(
            "Snapshot storage is required when snapshots are enabled.");
    }
    std::vector<storage::SnapshotRecord> snapshot_records;
    if (snapshots_) {
        snapshot_recovery_ = snapshots_->Load(
            [&snapshot_records](const storage::SnapshotRecord& record) {
                snapshot_records.push_back(record);
            });
        if (snapshot_recovery_.metadata.has_value()) {
            const std::uint64_t snapshot_sequence =
                snapshot_recovery_.metadata->last_sequence;
            for (const storage::SnapshotRecord& record : snapshot_records) {
                ReplaySnapshotRecord(record, snapshot_sequence);
            }
            engine_.SetSnapshotSequence(snapshot_sequence);
            last_sequence_ = snapshot_sequence;
        }
    }
    last_sequence_ = std::max(last_sequence_, engine_.ManifestSequence());
    if (wal_) {
        recovery_stats_ =
            wal_->Recover(last_sequence_,
                          [this](const storage::WalRecord& record) {
                              ReplayRecord(record);
                          });
        last_sequence_ = wal_->LastSequence();
    }
    const std::int64_t now_unix_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count();
    for (const storage::StorageRecord& record : engine_.Entries()) {
        if (!record.expiration_unix_ms.has_value()) {
            continue;
        }
        const std::int64_t remaining =
            *record.expiration_unix_ms - now_unix_ms;
        Clock::time_point expiration;
        std::int64_t ignored_unix_ms = 0;
        if (remaining <= 0 ||
            !TryGetExpiration(Clock::now(),
                              std::chrono::milliseconds{remaining},
                              expiration, ignored_unix_ms)) {
            throw storage::StorageError(
                "Recovered expiration cannot be represented by this system.");
        }
        expirations_.insert_or_assign(record.key, expiration);
        expiration_unix_ms_.insert_or_assign(record.key,
                                             *record.expiration_unix_ms);
    }
    if (!snapshot_recovery_.metadata.has_value() &&
        (snapshot_recovery_.invalid_primary ||
         snapshot_recovery_.invalid_backup) &&
        (!recovery_stats_.has_value() ||
         recovery_stats_->records_processed == 0)) {
        throw storage::SnapshotError(
            "No valid snapshot or complete WAL history is available.");
    }
    engine_.StartCompaction();
    if (wal_) {
        wal_->StartSyncWorker();
    }
    cleanup_thread_ = std::thread(&Database::ExpirationWorker, this);
    try {
        if (periodic_snapshots_enabled_) {
            snapshot_thread_ = std::thread(&Database::SnapshotWorker, this);
        }
    } catch (...) {
        {
            const std::lock_guard lock(mutex_);
            stopping_ = true;
        }
        cleanup_condition_.notify_one();
        if (cleanup_thread_.joinable()) {
            cleanup_thread_.join();
        }
        throw;
    }
}

Database::~Database() {
    try {
        Shutdown();
    } catch (...) {
    }
}

void Database::Shutdown() {
    std::call_once(shutdown_once_, [this] {
        {
            const std::lock_guard lock(mutex_);
            stopping_ = true;
        }
        cleanup_condition_.notify_one();
        if (cleanup_thread_.joinable()) {
            cleanup_thread_.join();
        }
        {
            const std::lock_guard lock(snapshot_wait_mutex_);
            snapshot_stopping_ = true;
        }
        snapshot_condition_.notify_one();
        if (snapshot_thread_.joinable()) {
            snapshot_thread_.join();
        }
        try {
            if (snapshot_on_shutdown_) {
                SaveSnapshot();
            }
        } catch (...) {
            shutdown_error_ = std::current_exception();
            try {
                std::rethrow_exception(shutdown_error_);
            } catch (const std::exception& error) {
                ReportSnapshotError("Shutdown snapshot failed: " +
                                    std::string(error.what()));
            } catch (...) {
                ReportSnapshotError("Shutdown snapshot failed.");
            }
        }
        try {
            if (wal_) {
                const std::lock_guard lock(mutex_);
                wal_->Shutdown();
            }
        } catch (...) {
            if (!shutdown_error_) {
                shutdown_error_ = std::current_exception();
            }
        }
        try {
            engine_.Shutdown();
        } catch (...) {
            if (!shutdown_error_) {
                shutdown_error_ = std::current_exception();
            }
        }
    });
    if (shutdown_error_) {
        std::rethrow_exception(shutdown_error_);
    }
}

const std::optional<storage::WalRecoveryStats>&
Database::RecoveryStats() const noexcept {
    return recovery_stats_;
}

const storage::SnapshotRecoveryInfo& Database::SnapshotRecovery() const
    noexcept {
    return snapshot_recovery_;
}

void Database::SaveSnapshot() {
    if (!snapshots_) {
        throw storage::SnapshotError("Snapshots are not enabled.");
    }
    const std::lock_guard snapshot_lock(snapshot_operation_mutex_);
    std::vector<storage::SnapshotRecord> records;
    std::vector<std::string> snapshot_keys;
    std::uint64_t sequence = 0;
    try {
        {
            const std::lock_guard lock(mutex_);
            const Clock::time_point now = Clock::now();
            RemoveExpiredLocked(now);
            const auto entries = engine_.Entries();
            records.reserve(entries.size());
            snapshot_keys.reserve(entries.size());
            for (const storage::StorageRecord& entry : entries) {
                records.push_back(storage::SnapshotRecord{
                    entry.key, entry.value, entry.expiration_unix_ms});
                snapshot_keys.push_back(entry.key);
            }
            sequence = last_sequence_;
            engine_.BeginSnapshot(sequence, snapshot_keys);
        }

        static_cast<void>(snapshots_->Write(records, sequence));
        engine_.CommitSnapshot();
    } catch (const std::exception& error) {
        engine_.AbortSnapshot();
        throw storage::SnapshotError(error.what());
    } catch (...) {
        engine_.AbortSnapshot();
        throw storage::SnapshotError("Unknown snapshot failure.");
    }
}

storage::StorageStats Database::StorageStatistics() const {
    return engine_.Stats();
}

bool Database::CompactStorageNow() {
    return engine_.CompactNow();
}

void Database::Set(std::string key, std::string value) {
    const std::lock_guard lock(mutex_);
    const std::uint64_t sequence = AppendRecordLocked(storage::WalRecord{
        storage::WalOperation::Set, key, value, std::nullopt});
    engine_.Apply(storage::StorageRecord{key, value, sequence, std::nullopt,
                                         false, false});
    expirations_.erase(key);
    expiration_unix_ms_.erase(key);
}

bool Database::Set(std::string key, std::string value,
                   std::chrono::milliseconds ttl) {
    if (ttl.count() <= 0) {
        return false;
    }

    const std::lock_guard lock(mutex_);
    Clock::time_point expiration;
    std::int64_t expiration_unix_ms = 0;
    if (!TryGetExpiration(Clock::now(), ttl, expiration,
                          expiration_unix_ms)) {
        return false;
    }
    const std::uint64_t sequence = AppendRecordLocked(storage::WalRecord{
        storage::WalOperation::Set, key, value, expiration_unix_ms});
    engine_.Apply(storage::StorageRecord{key, value, sequence,
                                         expiration_unix_ms, false, false});
    expirations_.insert_or_assign(key, expiration);
    expiration_unix_ms_.insert_or_assign(key, expiration_unix_ms);
    return true;
}

std::optional<std::string> Database::Get(std::string_view key) const {
    const std::lock_guard lock(mutex_);
    if (RemoveIfExpiredLocked(key, Clock::now())) {
        return std::nullopt;
    }
    const auto record = engine_.Get(key);
    if (!record.has_value()) {
        return std::nullopt;
    }
    return record->value;
}

bool Database::Delete(std::string_view key) {
    const std::lock_guard lock(mutex_);
    if (RemoveIfExpiredLocked(key, Clock::now())) {
        return false;
    }
    if (!engine_.Get(key).has_value()) {
        return false;
    }
    const std::string key_string(key);
    const std::uint64_t sequence = AppendRecordLocked(storage::WalRecord{
        storage::WalOperation::Delete, key_string, {}, std::nullopt});
    engine_.Apply(storage::StorageRecord{key_string, {}, sequence,
                                         std::nullopt, true, false});
    expirations_.erase(std::string(key));
    expiration_unix_ms_.erase(std::string(key));
    return true;
}

bool Database::Exists(std::string_view key) const {
    const std::lock_guard lock(mutex_);
    if (RemoveIfExpiredLocked(key, Clock::now())) {
        return false;
    }
    return engine_.Get(key).has_value();
}

std::size_t Database::Size() const {
    const std::lock_guard lock(mutex_);
    RemoveExpiredLocked(Clock::now());
    return engine_.Entries().size();
}

void Database::Clear() {
    const std::lock_guard lock(mutex_);
    const std::uint64_t sequence = AppendRecordLocked(storage::WalRecord{
        storage::WalOperation::FlushDatabase, {}, {}, std::nullopt});
    engine_.ApplyFlush(sequence);
    expirations_.clear();
    expiration_unix_ms_.clear();
}

std::optional<bool> Database::Expire(std::string_view key,
                                     std::chrono::milliseconds ttl) {
    const std::lock_guard lock(mutex_);
    const Clock::time_point now = Clock::now();
    if (RemoveIfExpiredLocked(key, now) || !engine_.Get(key).has_value()) {
        return false;
    }
    if (ttl.count() <= 0) {
        const std::string key_string(key);
        const std::uint64_t sequence = AppendRecordLocked(storage::WalRecord{
            storage::WalOperation::Delete, std::string(key), {},
            std::nullopt});
        engine_.Apply(storage::StorageRecord{key_string, {}, sequence,
                                             std::nullopt, true, false});
        expirations_.erase(std::string(key));
        expiration_unix_ms_.erase(std::string(key));
        return true;
    }

    Clock::time_point expiration;
    std::int64_t expiration_unix_ms = 0;
    if (!TryGetExpiration(now, ttl, expiration, expiration_unix_ms)) {
        return std::nullopt;
    }
    const auto current = engine_.Get(key);
    if (!current.has_value()) {
        return false;
    }
    const std::string key_string(key);
    const std::uint64_t sequence = AppendRecordLocked(storage::WalRecord{
        storage::WalOperation::Set, key_string, current->value,
        expiration_unix_ms});
    engine_.Apply(storage::StorageRecord{key_string, current->value, sequence,
                                         expiration_unix_ms, false, false});
    expirations_.insert_or_assign(std::string(key), expiration);
    expiration_unix_ms_.insert_or_assign(std::string(key),
                                         expiration_unix_ms);
    return true;
}

bool Database::Persist(std::string_view key) {
    const std::lock_guard lock(mutex_);
    if (RemoveIfExpiredLocked(key, Clock::now()) ||
        !engine_.Get(key).has_value()) {
        return false;
    }
    const auto expiration = expirations_.find(std::string(key));
    if (expiration == expirations_.end()) {
        return false;
    }
    const auto current = engine_.Get(key);
    if (!current.has_value()) {
        return false;
    }
    const std::string key_string(key);
    const std::uint64_t sequence = AppendRecordLocked(storage::WalRecord{
        storage::WalOperation::Set, key_string, current->value, std::nullopt});
    engine_.Apply(storage::StorageRecord{key_string, current->value, sequence,
                                         std::nullopt, false, false});
    expirations_.erase(expiration);
    expiration_unix_ms_.erase(std::string(key));
    return true;
}

std::int64_t Database::TtlSeconds(std::string_view key) const {
    const std::int64_t ttl_milliseconds = TtlMilliseconds(key);
    if (ttl_milliseconds < 0) {
        return ttl_milliseconds;
    }
    return ttl_milliseconds / 1000;
}

std::int64_t Database::TtlMilliseconds(std::string_view key) const {
    const std::lock_guard lock(mutex_);
    const Clock::time_point now = Clock::now();
    if (RemoveIfExpiredLocked(key, now) || !engine_.Get(key).has_value()) {
        return -2;
    }
    const auto expiration = expirations_.find(std::string(key));
    if (expiration == expirations_.end()) {
        return -1;
    }
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               expiration->second - now)
        .count();
}

bool Database::RemoveIfExpiredLocked(std::string_view key,
                                     Clock::time_point now) const {
    const auto expiration = expirations_.find(std::string(key));
    if (expiration == expirations_.end() || expiration->second > now) {
        return false;
    }

    expirations_.erase(expiration);
    expiration_unix_ms_.erase(std::string(key));
    return true;
}

bool Database::TryGetExpiration(Clock::time_point now,
                                std::chrono::milliseconds ttl,
                                Clock::time_point& expiration,
                                std::int64_t& expiration_unix_ms) const {
    const auto maximum_steady_ttl =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            Clock::time_point::max() - now);
    const auto wall_now = std::chrono::system_clock::now();
    const auto maximum_wall_ttl =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::time_point::max() - wall_now);
    if (ttl.count() > maximum_steady_ttl.count() ||
        ttl.count() > maximum_wall_ttl.count()) {
        return false;
    }
    expiration = now + std::chrono::duration_cast<Clock::duration>(ttl);
    const auto wall_expiration =
        wall_now + std::chrono::duration_cast<
                       std::chrono::system_clock::duration>(ttl);
    expiration_unix_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            wall_expiration.time_since_epoch())
            .count();
    if (expiration_unix_ms <= 0) {
        return false;
    }
    return true;
}

void Database::ReplayRecord(const storage::WalRecord& record) {
    switch (record.operation) {
    case storage::WalOperation::Set:
        if (record.expiration_unix_ms.has_value()) {
            const auto now_unix_ms =
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::system_clock::now().time_since_epoch())
                    .count();
            if (*record.expiration_unix_ms <= now_unix_ms) {
                engine_.Apply(storage::StorageRecord{
                    record.key, {}, record.sequence, std::nullopt, true, false});
                expirations_.erase(record.key);
                expiration_unix_ms_.erase(record.key);
                return;
            }
            const std::int64_t remaining =
                *record.expiration_unix_ms - now_unix_ms;
            Clock::time_point expiration;
            std::int64_t ignored_unix_ms = 0;
            if (!TryGetExpiration(Clock::now(),
                                  std::chrono::milliseconds{remaining},
                                  expiration, ignored_unix_ms)) {
                throw storage::WalError(
                    "WAL expiration cannot be represented by this system.");
            }
            engine_.Apply(storage::StorageRecord{
                record.key, record.value, record.sequence,
                record.expiration_unix_ms, false, false});
            expirations_.insert_or_assign(record.key, expiration);
            expiration_unix_ms_.insert_or_assign(
                record.key, *record.expiration_unix_ms);
        } else {
            engine_.Apply(storage::StorageRecord{
                record.key, record.value, record.sequence, std::nullopt, false,
                false});
            expirations_.erase(record.key);
            expiration_unix_ms_.erase(record.key);
        }
        break;
    case storage::WalOperation::Delete:
        engine_.Apply(storage::StorageRecord{
            record.key, {}, record.sequence, std::nullopt, true, false});
        expirations_.erase(record.key);
        expiration_unix_ms_.erase(record.key);
        break;
    case storage::WalOperation::FlushDatabase:
        engine_.ApplyFlush(record.sequence);
        expirations_.clear();
        expiration_unix_ms_.clear();
        break;
    }
}

void Database::ReplaySnapshotRecord(const storage::SnapshotRecord& record,
                                    std::uint64_t sequence) {
    if (record.expiration_unix_ms.has_value()) {
        const std::int64_t now_unix_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch())
                .count();
        if (*record.expiration_unix_ms <= now_unix_ms) {
            return;
        }
        const std::int64_t remaining =
            *record.expiration_unix_ms - now_unix_ms;
        Clock::time_point expiration;
        std::int64_t ignored_unix_ms = 0;
        if (!TryGetExpiration(Clock::now(),
                              std::chrono::milliseconds{remaining},
                              expiration, ignored_unix_ms)) {
            throw storage::SnapshotError(
                "Snapshot expiration cannot be represented by this system.");
        }
        engine_.LoadSnapshotRecord(storage::StorageRecord{
            record.key, record.value, sequence, record.expiration_unix_ms, false,
            true});
        expirations_.insert_or_assign(record.key, expiration);
        expiration_unix_ms_.insert_or_assign(
            record.key, *record.expiration_unix_ms);
        return;
    }

    engine_.LoadSnapshotRecord(storage::StorageRecord{
        record.key, record.value, sequence, std::nullopt, false, true});
    expirations_.erase(record.key);
    expiration_unix_ms_.erase(record.key);
}

std::uint64_t Database::AppendRecordLocked(const storage::WalRecord& record) {
    if (wal_) {
        last_sequence_ = wal_->Append(record);
        return last_sequence_;
    }
    if (last_sequence_ == std::numeric_limits<std::uint64_t>::max()) {
        throw std::overflow_error("Database sequence number space is exhausted.");
    }
    ++last_sequence_;
    return last_sequence_;
}

void Database::SnapshotWorker() {
    std::unique_lock lock(snapshot_wait_mutex_);
    while (!snapshot_stopping_) {
        if (snapshot_condition_.wait_for(
                lock, snapshot_interval_,
                [this] { return snapshot_stopping_; })) {
            break;
        }
        lock.unlock();
        try {
            SaveSnapshot();
        } catch (const std::exception& error) {
            ReportSnapshotError("Automatic snapshot failed: " +
                                std::string(error.what()));
        } catch (...) {
            ReportSnapshotError("Automatic snapshot failed.");
        }
        lock.lock();
    }
}

void Database::ReportSnapshotError(std::string message) const noexcept {
    if (snapshot_error_handler_) {
        try {
            snapshot_error_handler_(message);
            return;
        } catch (...) {
        }
    }
    std::cerr << message << '\n';
}

void Database::RemoveExpiredLocked(Clock::time_point now) const {
    for (auto expiration = expirations_.begin();
         expiration != expirations_.end();) {
        if (expiration->second <= now) {
            expiration_unix_ms_.erase(expiration->first);
            expiration = expirations_.erase(expiration);
        } else {
            ++expiration;
        }
    }
}

void Database::ExpirationWorker() {
    std::unique_lock lock(mutex_);
    while (!stopping_) {
        if (cleanup_condition_.wait_for(lock, cleanup_interval_,
                                        [this] { return stopping_; })) {
            break;
        }
        RemoveExpiredLocked(Clock::now());
    }
}

}  // namespace miniredis::database
