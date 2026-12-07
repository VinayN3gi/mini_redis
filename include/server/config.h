#pragma once

#include "utils/logger.h"

#include <filesystem>

namespace miniredis::server {

struct ServerConfig {
    unsigned short port{6379};
    unsigned int max_clients{100};
    unsigned int worker_threads{4};
    unsigned int max_pending_connections{100};
    unsigned int expiration_cleanup_interval_ms{100};
    utils::LogLevel log_level{utils::LogLevel::Info};
    std::filesystem::path data_directory{"./data"};
};

ServerConfig LoadServerConfig(const std::filesystem::path& file_path);

}  // namespace miniredis::server
