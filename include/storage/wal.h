#pragma once

#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>

namespace miniredis::storage {

inline constexpr std::size_t kDefaultMaximumWalRecordSize = 67108864;
inline constexpr std::size_t kMinimumWalRecordSize = 24;

enum class WalSyncPolicy {
    Always,
    EverySecond
};

enum class WalOperation : std::uint8_t {
    Set = 1,
    Delete = 2,
    FlushDatabase = 3
};

struct WalRecord {
    WalOperation operation{WalOperation::FlushDatabase};
    std::string key;
    std::string value;
    std::optional<std::int64_t> expiration_unix_ms;
    std::uint64_t sequence{0};
};

struct WalRecoveryStats {
    std::uint64_t records_processed{0};
    std::uint64_t set_operations{0};
    std::uint64_t delete_operations{0};
    std::uint64_t flushdb_operations{0};
    std::uint64_t records_replayed{0};
    std::uint64_t records_skipped{0};
    bool incomplete_trailing_record{false};
    bool corrupted_trailing_record{false};
};

class WalError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

class WriteAheadLog {
public:
    WriteAheadLog(std::filesystem::path path, WalSyncPolicy sync_policy,
                  std::size_t max_record_size);
    ~WriteAheadLog();

    WriteAheadLog(const WriteAheadLog&) = delete;
    WriteAheadLog& operator=(const WriteAheadLog&) = delete;
    WriteAheadLog(WriteAheadLog&&) = delete;
    WriteAheadLog& operator=(WriteAheadLog&&) = delete;

    [[nodiscard]] WalRecoveryStats Recover(
        const std::function<void(const WalRecord&)>& replay);
    [[nodiscard]] WalRecoveryStats Recover(
        std::uint64_t snapshot_sequence,
        const std::function<void(const WalRecord&)>& replay);
    void StartSyncWorker();
    std::uint64_t Append(const WalRecord& record);
    [[nodiscard]] std::uint64_t LastSequence() const;
    void PruneThrough(std::uint64_t sequence);
    void Shutdown();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace miniredis::storage
