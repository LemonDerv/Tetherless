#pragma once

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string_view>

namespace tetherless::core {

enum class LogLevel : uint8_t {
    debug = 0,
    info = 1,
    warning = 2,
    error = 3,
};

// Thread-safe RAII file logger. Replaces ersc.dll's abort-on-error macro (Bug #7).
class Logger {
public:
    explicit Logger(LogLevel min_level = LogLevel::info) noexcept : min_level_(min_level) {}

    bool open_file(const std::filesystem::path& path);
    void set_level(LogLevel level);
    void log(LogLevel level, std::string_view subsystem, std::string_view message);

    void debug(std::string_view subsystem, std::string_view message) {
        log(LogLevel::debug, subsystem, message);
    }
    void info(std::string_view subsystem, std::string_view message) {
        log(LogLevel::info, subsystem, message);
    }
    void warning(std::string_view subsystem, std::string_view message) {
        log(LogLevel::warning, subsystem, message);
    }
    void error(std::string_view subsystem, std::string_view message) {
        log(LogLevel::error, subsystem, message);
    }

private:
    mutable std::mutex mutex_;
    LogLevel min_level_;
    std::ofstream file_;
};

}  // namespace tetherless::core
