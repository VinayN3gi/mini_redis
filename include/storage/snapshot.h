#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace miniredis::storage {

inline constexpr std::size_t kDefaultMaximumSnapshotRecordSize = 67108864;

struct SnapshotRecord {
    std::string key;
    std::string value;
    std::optional<std::int64_t> expiration_unix_ms;
};

struct SnapshotMetadata {
    std::int64_t created_unix_ms{0};
    std::uint64_t last_sequence{0};
    std::uint64_t record_count{0};
};

struct SnapshotRecoveryInfo {
    std::optional<SnapshotMetadata> metadata;
    bool used_backup{false};
    bool invalid_primary{false};
    bool invalid_backup{false};
};

class SnapshotError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

class SnapshotStore {
public:
    using ReplayCallback = std::function<void(const SnapshotRecord&)>;

    SnapshotStore(std::filesystem::path path,
                  std::size_t max_record_size =
                      kDefaultMaximumSnapshotRecordSize);

    [[nodiscard]] SnapshotRecoveryInfo Load(const ReplayCallback& replay) const;
    [[nodiscard]] SnapshotMetadata Write(
        const std::vector<SnapshotRecord>& records,
        std::uint64_t last_sequence) const;
    [[nodiscard]] std::optional<SnapshotMetadata> BackupMetadata() const;

    [[nodiscard]] const std::filesystem::path& Path() const noexcept;

private:
    std::filesystem::path path_;
    std::size_t max_record_size_;
};

}  // namespace miniredis::storage
