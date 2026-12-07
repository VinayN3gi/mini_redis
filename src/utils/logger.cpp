#include "utils/logger.h"

#include <chrono>
#include <ctime>
#include <iomanip>
#include <iostream>
#include <stdexcept>

namespace miniredis::utils {
namespace {

const char* ToString(LogLevel level) {
    switch (level) {
    case LogLevel::Debug:
        return "DEBUG";
    case LogLevel::Info:
        return "INFO";
    case LogLevel::Warning:
        return "WARNING";
    case LogLevel::Error:
        return "ERROR";
    }

    return "UNKNOWN";
}

}  // namespace

void Logger::Initialize(LogLevel minimum_level) {
    const std::lock_guard<std::mutex> lock(mutex_);
    minimum_level_ = minimum_level;
    initialized_ = true;
}

bool Logger::IsInitialized() const {
    const std::lock_guard<std::mutex> lock(mutex_);
    return initialized_;
}

void Logger::Debug(std::string_view message) {
    Log(LogLevel::Debug, message);
}

void Logger::Info(std::string_view message) {
    Log(LogLevel::Info, message);
}

void Logger::Warning(std::string_view message) {
    Log(LogLevel::Warning, message);
}

void Logger::Error(std::string_view message) {
    Log(LogLevel::Error, message);
}

void Logger::Log(LogLevel level, std::string_view message) {
    const std::lock_guard<std::mutex> lock(mutex_);
    if (!initialized_) {
        throw std::logic_error("Logger must be initialized before logging.");
    }
    if (static_cast<int>(level) < static_cast<int>(minimum_level_)) {
        return;
    }

    const auto now = std::chrono::system_clock::now();
    const std::time_t time = std::chrono::system_clock::to_time_t(now);
    std::tm local_time{};
#if defined(_WIN32)
    localtime_s(&local_time, &time);
#else
    localtime_r(&time, &local_time);
#endif

    std::cout << '[' << std::put_time(&local_time, "%Y-%m-%d %H:%M:%S") << "] "
              << '[' << ToString(level) << "] " << message << '\n';
}

}  // namespace miniredis::utils
