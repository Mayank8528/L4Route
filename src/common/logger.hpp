#pragma once

#include <atomic>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace l4route::log {

enum class Level {
    Debug,
    Info,
    Warn,
    Error
};

enum class Format {
    Text,
    Json
};

/// Initialize global logger format ("text" or "json") and minimum level.
void init(const std::string& format_str);

/// Write a structured log line to stderr.
void emit(Level level, std::string_view message,
          const std::vector<std::pair<std::string, std::string>>& fields = {});

inline void debug(std::string_view msg, const std::vector<std::pair<std::string, std::string>>& fields = {}) {
    emit(Level::Debug, msg, fields);
}

inline void info(std::string_view msg, const std::vector<std::pair<std::string, std::string>>& fields = {}) {
    emit(Level::Info, msg, fields);
}

inline void warn(std::string_view msg, const std::vector<std::pair<std::string, std::string>>& fields = {}) {
    emit(Level::Warn, msg, fields);
}

inline void error(std::string_view msg, const std::vector<std::pair<std::string, std::string>>& fields = {}) {
    emit(Level::Error, msg, fields);
}

} // namespace l4route::log
