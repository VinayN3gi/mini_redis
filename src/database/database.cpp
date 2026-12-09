#include "database/database.h"

#include <limits>
#include <stdexcept>
#include <utility>

namespace miniredis::database {

Database::Database(std::chrono::milliseconds cleanup_interval,
                   std::unique_ptr<storage::WriteAheadLog> wal)
    : cleanup_interval_(cleanup_interval), wal_(std::move(wal)) {
    if (cleanup_interval_.count() <= 0) {
        throw std::invalid_argument("Cleanup interval must be positive.");
    }
    if (wal_) {
        recovery_stats_ =
            wal_->Recover([this](const storage::WalRecord& record) {
                ReplayRecord(record);
            });
        wal_->StartSyncWorker();
    }
    cleanup_thread_ = std::thread(&Database::ExpirationWorker, this);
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
        try {
            if (wal_) {
                const std::lock_guard lock(mutex_);
                wal_->Shutdown();
            }
        } catch (...) {
            shutdown_error_ = std::current_exception();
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

void Database::Set(std::string key, std::string value) {
    const std::lock_guard lock(mutex_);
    if (wal_) {
        wal_->Append(storage::WalRecord{
            storage::WalOperation::Set, key, value, std::nullopt});
    }
    store_.Set(key, std::move(value));
    expirations_.erase(key);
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
    if (wal_) {
        wal_->Append(storage::WalRecord{
            storage::WalOperation::Set, key, value, expiration_unix_ms});
    }
    store_.Set(key, std::move(value));
    expirations_.insert_or_assign(key, expiration);
    return true;
}

std::optional<std::string> Database::Get(std::string_view key) const {
    const std::lock_guard lock(mutex_);
    if (RemoveIfExpiredLocked(key, Clock::now())) {
        return std::nullopt;
    }
    return store_.Get(key);
}

bool Database::Delete(std::string_view key) {
    const std::lock_guard lock(mutex_);
    if (RemoveIfExpiredLocked(key, Clock::now())) {
        return false;
    }
    if (!store_.Exists(key)) {
        return false;
    }
    if (wal_) {
        wal_->Append(storage::WalRecord{
            storage::WalOperation::Delete, std::string(key), {}, std::nullopt});
    }
    expirations_.erase(std::string(key));
    return store_.Delete(key);
}

bool Database::Exists(std::string_view key) const {
    const std::lock_guard lock(mutex_);
    if (RemoveIfExpiredLocked(key, Clock::now())) {
        return false;
    }
    return store_.Exists(key);
}

std::size_t Database::Size() const {
    const std::lock_guard lock(mutex_);
    RemoveExpiredLocked(Clock::now());
    return store_.Size();
}

void Database::Clear() {
    const std::lock_guard lock(mutex_);
    if (wal_) {
        wal_->Append(storage::WalRecord{
            storage::WalOperation::FlushDatabase, {}, {}, std::nullopt});
    }
    store_.Clear();
    expirations_.clear();
}

std::optional<bool> Database::Expire(std::string_view key,
                                     std::chrono::milliseconds ttl) {
    const std::lock_guard lock(mutex_);
    const Clock::time_point now = Clock::now();
    if (RemoveIfExpiredLocked(key, now) || !store_.Exists(key)) {
        return false;
    }
    if (ttl.count() <= 0) {
        if (wal_) {
            wal_->Append(storage::WalRecord{
                storage::WalOperation::Delete, std::string(key), {},
                std::nullopt});
        }
        static_cast<void>(store_.Delete(key));
        expirations_.erase(std::string(key));
        return true;
    }

    Clock::time_point expiration;
    std::int64_t expiration_unix_ms = 0;
    if (!TryGetExpiration(now, ttl, expiration, expiration_unix_ms)) {
        return std::nullopt;
    }
    const std::optional<std::string> value = store_.Get(key);
    if (!value.has_value()) {
        return false;
    }
    if (wal_) {
        wal_->Append(storage::WalRecord{
            storage::WalOperation::Set, std::string(key), *value,
            expiration_unix_ms});
    }
    expirations_.insert_or_assign(std::string(key), expiration);
    return true;
}

bool Database::Persist(std::string_view key) {
    const std::lock_guard lock(mutex_);
    if (RemoveIfExpiredLocked(key, Clock::now()) || !store_.Exists(key)) {
        return false;
    }
    const auto expiration = expirations_.find(std::string(key));
    if (expiration == expirations_.end()) {
        return false;
    }
    if (wal_) {
        const std::optional<std::string> value = store_.Get(key);
        if (!value.has_value()) {
            return false;
        }
        wal_->Append(storage::WalRecord{
            storage::WalOperation::Set, std::string(key), *value, std::nullopt});
    }
    expirations_.erase(expiration);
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
    if (RemoveIfExpiredLocked(key, now) || !store_.Exists(key)) {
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
    static_cast<void>(store_.Delete(key));
    expirations_.erase(expiration);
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
                static_cast<void>(store_.Delete(record.key));
                expirations_.erase(record.key);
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
            store_.Set(record.key, record.value);
            expirations_.insert_or_assign(record.key, expiration);
        } else {
            store_.Set(record.key, record.value);
            expirations_.erase(record.key);
        }
        break;
    case storage::WalOperation::Delete:
        static_cast<void>(store_.Delete(record.key));
        expirations_.erase(record.key);
        break;
    case storage::WalOperation::FlushDatabase:
        store_.Clear();
        expirations_.clear();
        break;
    }
}

void Database::RemoveExpiredLocked(Clock::time_point now) const {
    for (auto expiration = expirations_.begin();
         expiration != expirations_.end();) {
        if (expiration->second <= now) {
            static_cast<void>(store_.Delete(expiration->first));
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
