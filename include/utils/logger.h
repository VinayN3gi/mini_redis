#pragma once

#include <mutex>
#include <string_view>

namespace miniredis::utils {

enum class LogLevel {
    Debug,
    Info,
    Warning,
    Error
};

class Logger {
public:
    void Initialize(LogLevel minimum_level);
    [[nodiscard]] bool IsInitialized() const;

    void Debug(std::string_view message);
    void Info(std::string_view message);
    void Warning(std::string_view message);
    void Error(std::string_view message);

private:
    void Log(LogLevel level, std::string_view message);

    mutable std::mutex mutex_;
    LogLevel minimum_level_{LogLevel::Info};
    bool initialized_{false};
};

}  // namespace miniredis::utils
