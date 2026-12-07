#include "core/logging.hpp"

#include <chrono>

namespace tetherless::core {

namespace {

std::string_view level_tag(LogLevel level) noexcept {
    switch (level) {
        case LogLevel::debug: return "DEBUG";
        case LogLevel::info: return "INFO";
        case LogLevel::warning: return "WARN";
        case LogLevel::error: return "ERROR";
    }
    return "INFO";
}

}  // namespace

bool Logger::open_file(const std::filesystem::path& path) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (file_.is_open()) {
        file_.close();
    }
    file_.clear();
    file_.open(path, std::ios::out | std::ios::app);
    return file_.is_open();
}

void Logger::set_level(LogLevel level) {
    std::lock_guard<std::mutex> lock(mutex_);
    min_level_ = level;
}

void Logger::log(LogLevel level, std::string_view subsystem, std::string_view message) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (level < min_level_ || !file_.is_open()) {
        return;
    }

    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now).count();

    file_ << '[' << ms << "ms][" << level_tag(level) << "][" << subsystem << "] " << message << '\n';
    if (level >= LogLevel::error) {
        file_.flush();
    }
}

}  // namespace tetherless::core
