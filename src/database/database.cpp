#include "database/database.h"

#include <stdexcept>
#include <utility>

namespace miniredis::database {

Database::Database(std::chrono::milliseconds cleanup_interval)
    : cleanup_interval_(cleanup_interval) {
    if (cleanup_interval_.count() <= 0) {
        throw std::invalid_argument("Cleanup interval must be positive.");
    }
    cleanup_thread_ = std::thread(&Database::ExpirationWorker, this);
}

Database::~Database() {
    Shutdown();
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
    });
}

void Database::Set(std::string key, std::string value) {
    const std::lock_guard lock(mutex_);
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
    if (!TryGetExpiration(Clock::now(), ttl, expiration)) {
        return false;
    }
    store_.Set(key, std::move(value));
    expirations_.insert_or_assign(std::move(key), expiration);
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
        static_cast<void>(store_.Delete(key));
        expirations_.erase(std::string(key));
        return true;
    }

    Clock::time_point expiration;
    if (!TryGetExpiration(now, ttl, expiration)) {
        return std::nullopt;
    }
    expirations_.insert_or_assign(std::string(key), expiration);
    return true;
}

bool Database::Persist(std::string_view key) {
    const std::lock_guard lock(mutex_);
    if (RemoveIfExpiredLocked(key, Clock::now()) || !store_.Exists(key)) {
        return false;
    }
    return expirations_.erase(std::string(key)) != 0;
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
                                Clock::time_point& expiration) const {
    const auto maximum_ttl =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            Clock::time_point::max() - now);
    if (ttl.count() > maximum_ttl.count()) {
        return false;
    }
    expiration = now + std::chrono::duration_cast<Clock::duration>(ttl);
    return true;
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
