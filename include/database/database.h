#pragma once

#include "database/hash_store.h"
#include "storage/wal.h"

#include <chrono>
#include <cstddef>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>

namespace miniredis::database {

class Database {
public:
    explicit Database(
        std::chrono::milliseconds cleanup_interval =
            std::chrono::milliseconds{100},
        std::unique_ptr<storage::WriteAheadLog> wal = nullptr);
    ~Database();

    Database(const Database&) = delete;
    Database& operator=(const Database&) = delete;
    Database(Database&&) = delete;
    Database& operator=(Database&&) = delete;

    void Shutdown();
    [[nodiscard]] const std::optional<storage::WalRecoveryStats>&
    RecoveryStats() const noexcept;

    void Set(std::string key, std::string value);
    [[nodiscard]] bool Set(std::string key, std::string value,
                           std::chrono::milliseconds ttl);
    [[nodiscard]] std::optional<std::string> Get(std::string_view key) const;
    [[nodiscard]] bool Delete(std::string_view key);
    [[nodiscard]] bool Exists(std::string_view key) const;
    [[nodiscard]] std::size_t Size() const;
    void Clear();
    [[nodiscard]] std::optional<bool> Expire(
        std::string_view key, std::chrono::milliseconds ttl);
    [[nodiscard]] bool Persist(std::string_view key);
    [[nodiscard]] std::int64_t TtlSeconds(std::string_view key) const;
    [[nodiscard]] std::int64_t TtlMilliseconds(std::string_view key) const;

private:
    using Clock = std::chrono::steady_clock;

    [[nodiscard]] bool RemoveIfExpiredLocked(std::string_view key,
                                             Clock::time_point now) const;
    [[nodiscard]] bool TryGetExpiration(Clock::time_point now,
                                        std::chrono::milliseconds ttl,
                                        Clock::time_point& expiration,
                                        std::int64_t& expiration_unix_ms) const;
    void RemoveExpiredLocked(Clock::time_point now) const;
    void ReplayRecord(const storage::WalRecord& record);
    void ExpirationWorker();

    mutable std::mutex mutex_;
    mutable HashStore store_;
    mutable std::unordered_map<std::string, Clock::time_point> expirations_;
    const std::chrono::milliseconds cleanup_interval_;
    std::condition_variable cleanup_condition_;
    std::once_flag shutdown_once_;
    std::exception_ptr shutdown_error_;
    bool stopping_{false};
    std::thread cleanup_thread_;
    std::unique_ptr<storage::WriteAheadLog> wal_;
    std::optional<storage::WalRecoveryStats> recovery_stats_;
};

}  // namespace miniredis::database
