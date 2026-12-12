#include "server/config.h"
#include "server/thread_pool.h"

#include <charconv>
#include <cctype>
#include <fstream>
#include <stdexcept>
#include <string>
#include <string_view>

namespace miniredis::server {
namespace {

std::string_view Trim(std::string_view value) {
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.front()))) {
        value.remove_prefix(1);
    }
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back()))) {
        value.remove_suffix(1);
    }
    return value;
}

unsigned int ParseUnsigned(std::string_view value, const std::string& key,
                           std::size_t line_number) {
    unsigned int parsed_value = 0;
    const auto result =
        std::from_chars(value.data(), value.data() + value.size(), parsed_value);
    if (result.ec != std::errc{} || result.ptr != value.data() + value.size()) {
        throw std::runtime_error("Invalid value for '" + key + "' on line " +
                                 std::to_string(line_number) + ".");
    }
    return parsed_value;
}

utils::LogLevel ParseLogLevel(std::string_view value, std::size_t line_number) {
    if (value == "DEBUG") {
        return utils::LogLevel::Debug;
    }
    if (value == "INFO") {
        return utils::LogLevel::Info;
    }
    if (value == "WARNING") {
        return utils::LogLevel::Warning;
    }
    if (value == "ERROR") {
        return utils::LogLevel::Error;
    }
    throw std::runtime_error("Invalid log_level on line " +
                             std::to_string(line_number) + ".");
}

}  // namespace

ServerConfig LoadServerConfig(const std::filesystem::path& file_path) {
    std::ifstream config_file(file_path);
    if (!config_file) {
        throw std::runtime_error("Unable to open configuration file: " +
                                 file_path.string());
    }

    ServerConfig config;
    std::string line;
    std::size_t line_number = 0;
    while (std::getline(config_file, line)) {
        ++line_number;
        const std::string_view contents = Trim(line);
        if (contents.empty() || contents.front() == '#') {
            continue;
        }

        const std::size_t separator = contents.find('=');
        if (separator == std::string_view::npos) {
            throw std::runtime_error("Expected key=value on line " +
                                     std::to_string(line_number) + ".");
        }

        const std::string_view key = Trim(contents.substr(0, separator));
        const std::string_view value = Trim(contents.substr(separator + 1));
        if (key == "port") {
            const unsigned int port = ParseUnsigned(value, "port", line_number);
            if (port == 0 || port > 65535) {
                throw std::runtime_error("Port must be between 1 and 65535.");
            }
            config.port = static_cast<unsigned short>(port);
        } else if (key == "max_clients") {
            config.max_clients = ParseUnsigned(value, "max_clients", line_number);
            if (config.max_clients == 0) {
                throw std::runtime_error("max_clients must be greater than zero.");
            }
        } else if (key == "worker_threads") {
            config.worker_threads = ParseUnsigned(value, "worker_threads",
                                                  line_number);
            if (config.worker_threads == 0) {
                throw std::runtime_error("worker_threads must be greater than zero.");
            }
            if (config.worker_threads > kMaximumWorkerThreads) {
                throw std::runtime_error(
                    "worker_threads exceeds the supported maximum.");
            }
        } else if (key == "max_pending_connections") {
            config.max_pending_connections =
                ParseUnsigned(value, "max_pending_connections", line_number);
            if (config.max_pending_connections == 0) {
                throw std::runtime_error(
                    "max_pending_connections must be greater than zero.");
            }
            if (config.max_pending_connections > kMaximumPendingTasks) {
                throw std::runtime_error(
                    "max_pending_connections exceeds the supported maximum.");
            }
        } else if (key == "expiration_cleanup_interval_ms") {
            config.expiration_cleanup_interval_ms =
                ParseUnsigned(value, "expiration_cleanup_interval_ms",
                              line_number);
            if (config.expiration_cleanup_interval_ms == 0) {
                throw std::runtime_error(
                    "expiration_cleanup_interval_ms must be greater than zero.");
            }
        } else if (key == "log_level") {
            config.log_level = ParseLogLevel(value, line_number);
        } else if (key == "data_directory") {
            if (value.empty()) {
                throw std::runtime_error("data_directory cannot be empty.");
            }
            config.data_directory = std::string(value);
        } else if (key == "wal_enabled") {
            if (value == "true") {
                config.wal_enabled = true;
            } else if (value == "false") {
                config.wal_enabled = false;
            } else {
                throw std::runtime_error(
                    "wal_enabled must be either true or false on line " +
                    std::to_string(line_number) + ".");
            }
        } else if (key == "wal_path") {
            if (value.empty()) {
                throw std::runtime_error("wal_path cannot be empty.");
            }
            config.wal_path = std::string(value);
        } else if (key == "wal_sync_policy") {
            if (value == "always") {
                config.wal_sync_policy = storage::WalSyncPolicy::Always;
            } else if (value == "everysec") {
                config.wal_sync_policy = storage::WalSyncPolicy::EverySecond;
            } else {
                throw std::runtime_error(
                    "wal_sync_policy must be always or everysec on line " +
                    std::to_string(line_number) + ".");
            }
        } else if (key == "wal_max_record_size") {
            const unsigned int size =
                ParseUnsigned(value, "wal_max_record_size", line_number);
            if (size < storage::kMinimumWalRecordSize ||
                size > storage::kDefaultMaximumWalRecordSize) {
                throw std::runtime_error(
                    "wal_max_record_size must be between 24 and 67108864.");
            }
            config.wal_max_record_size = size;
        } else if (key == "snapshot_enabled") {
            if (value == "true") {
                config.snapshot_enabled = true;
            } else if (value == "false") {
                config.snapshot_enabled = false;
            } else {
                throw std::runtime_error(
                    "snapshot_enabled must be either true or false on line " +
                    std::to_string(line_number) + ".");
            }
        } else if (key == "snapshot_path") {
            if (value.empty()) {
                throw std::runtime_error("snapshot_path cannot be empty.");
            }
            config.snapshot_path = std::string(value);
        } else if (key == "snapshot_interval_seconds") {
            config.snapshot_interval_seconds =
                ParseUnsigned(value, "snapshot_interval_seconds", line_number);
            if (config.snapshot_interval_seconds == 0) {
                throw std::runtime_error(
                    "snapshot_interval_seconds must be greater than zero.");
            }
        } else if (key == "snapshot_on_shutdown") {
            if (value == "true") {
                config.snapshot_on_shutdown = true;
            } else if (value == "false") {
                config.snapshot_on_shutdown = false;
            } else {
                throw std::runtime_error(
                    "snapshot_on_shutdown must be either true or false on line " +
                    std::to_string(line_number) + ".");
            }
        } else if (key == "memtable_max_size_mb") {
            config.memtable_max_size_mb =
                ParseUnsigned(value, "memtable_max_size_mb", line_number);
            if (config.memtable_max_size_mb == 0 ||
                config.memtable_max_size_mb > 4096) {
                throw std::runtime_error(
                    "memtable_max_size_mb must be between 1 and 4096.");
            }
        } else if (key == "max_immutable_memtables") {
            config.max_immutable_memtables =
                ParseUnsigned(value, "max_immutable_memtables", line_number);
            if (config.max_immutable_memtables == 0 ||
                config.max_immutable_memtables > 1024) {
                throw std::runtime_error(
                    "max_immutable_memtables must be between 1 and 1024.");
            }
        } else if (key == "sstable_directory") {
            if (value.empty()) {
                throw std::runtime_error("sstable_directory cannot be empty.");
            }
            config.sstable_directory = std::string(value);
        } else if (key == "sstable_block_size_kb") {
            config.sstable_block_size_kb =
                ParseUnsigned(value, "sstable_block_size_kb", line_number);
            if (config.sstable_block_size_kb == 0 ||
                config.sstable_block_size_kb > 1024) {
                throw std::runtime_error(
                    "sstable_block_size_kb must be between 1 and 1024.");
            }
        } else if (key == "sstable_checksum_enabled") {
            if (value == "true") {
                config.sstable_checksum_enabled = true;
            } else if (value == "false") {
                config.sstable_checksum_enabled = false;
            } else {
                throw std::runtime_error(
                    "sstable_checksum_enabled must be either true or false "
                    "on line " +
                    std::to_string(line_number) + ".");
            }
        } else if (key == "compaction_enabled") {
            if (value == "true") {
                config.compaction_enabled = true;
            } else if (value == "false") {
                config.compaction_enabled = false;
            } else {
                throw std::runtime_error(
                    "compaction_enabled must be either true or false on line " +
                    std::to_string(line_number) + ".");
            }
        } else if (key == "compaction_strategy") {
            if (value != "leveled") {
                throw std::runtime_error(
                    "compaction_strategy must be leveled on line " +
                    std::to_string(line_number) + ".");
            }
            config.compaction_strategy = value;
        } else if (key == "level0_file_threshold") {
            config.level0_file_threshold =
                ParseUnsigned(value, "level0_file_threshold", line_number);
            if (config.level0_file_threshold < 2 ||
                config.level0_file_threshold > 1024) {
                throw std::runtime_error(
                    "level0_file_threshold must be between 2 and 1024.");
            }
        } else if (key == "level1_max_size_mb") {
            config.level1_max_size_mb =
                ParseUnsigned(value, "level1_max_size_mb", line_number);
            if (config.level1_max_size_mb == 0 ||
                config.level1_max_size_mb > 1048576) {
                throw std::runtime_error(
                    "level1_max_size_mb must be between 1 and 1048576.");
            }
        } else if (key == "max_compaction_input_files") {
            config.max_compaction_input_files =
                ParseUnsigned(value, "max_compaction_input_files", line_number);
            if (config.max_compaction_input_files < 2 ||
                config.max_compaction_input_files > 128) {
                throw std::runtime_error(
                    "max_compaction_input_files must be between 2 and 128.");
            }
        } else if (key == "compaction_interval_seconds") {
            config.compaction_interval_seconds = ParseUnsigned(
                value, "compaction_interval_seconds", line_number);
            if (config.compaction_interval_seconds == 0 ||
                config.compaction_interval_seconds > 86400) {
                throw std::runtime_error(
                    "compaction_interval_seconds must be between 1 and 86400.");
            }
        } else if (key == "tombstone_cleanup_enabled") {
            if (value == "true") {
                config.tombstone_cleanup_enabled = true;
            } else if (value == "false") {
                config.tombstone_cleanup_enabled = false;
            } else {
                throw std::runtime_error(
                    "tombstone_cleanup_enabled must be either true or false "
                    "on line " +
                    std::to_string(line_number) + ".");
            }
        } else {
            throw std::runtime_error("Unknown configuration key on line " +
                                     std::to_string(line_number) + ".");
        }
    }

    if (config_file.bad()) {
        throw std::runtime_error("Failed while reading configuration file: " +
                                 file_path.string());
    }
    return config;
}

}  // namespace miniredis::server
