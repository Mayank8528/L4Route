#include "common/logger.hpp"

#include <chrono>
#include <cstdlib>
#include <ctime>
#include <iomanip>
#include <iostream>
#include <nlohmann/json.hpp>
#include <thread>

namespace l4route::log {

namespace {
std::mutex g_log_mutex;
std::atomic<Format> g_format{Format::Text};
std::atomic<Level> g_min_level{Level::Info};

const char* level_str(Level lvl) {
    switch (lvl) {
        case Level::Debug: return "DEBUG";
        case Level::Info:  return "INFO";
        case Level::Warn:  return "WARN";
        case Level::Error: return "ERROR";
    }
    return "INFO";
}

std::string current_timestamp_iso() {
    using namespace std::chrono;
    auto now = system_clock::now();
    auto ms = duration_cast<milliseconds>(now.time_since_epoch()) % 1000;
    std::time_t tt = system_clock::to_time_t(now);
    std::tm tm_utc{};
#ifdef _WIN32
    gmtime_s(&tm_utc, &tt);
#else
    gmtime_r(&tt, &tm_utc);
#endif
    std::ostringstream oss;
    oss << std::put_time(&tm_utc, "%Y-%m-%dT%H:%M:%S")
        << '.' << std::setw(3) << std::setfill('0') << ms.count() << 'Z';
    return oss.str();
}
} // namespace

void init(const std::string& format_str) {
    if (format_str == "json") {
        g_format.store(Format::Json, std::memory_order_relaxed);
    } else {
        g_format.store(Format::Text, std::memory_order_relaxed);
    }

    if (const char* rust_log = std::getenv("RUST_LOG")) {
        std::string s(rust_log);
        if (s.find("debug") != std::string::npos || s.find("trace") != std::string::npos) {
            g_min_level.store(Level::Debug, std::memory_order_relaxed);
        } else if (s.find("warn") != std::string::npos) {
            g_min_level.store(Level::Warn, std::memory_order_relaxed);
        } else if (s.find("error") != std::string::npos) {
            g_min_level.store(Level::Error, std::memory_order_relaxed);
        }
    }
    if (const char* log_level = std::getenv("LOG_LEVEL")) {
        std::string s(log_level);
        if (s == "debug" || s == "DEBUG") g_min_level.store(Level::Debug, std::memory_order_relaxed);
        else if (s == "warn" || s == "WARN") g_min_level.store(Level::Warn, std::memory_order_relaxed);
        else if (s == "error" || s == "ERROR") g_min_level.store(Level::Error, std::memory_order_relaxed);
        else g_min_level.store(Level::Info, std::memory_order_relaxed);
    }
}

void emit(Level level, std::string_view message,
          const std::vector<std::pair<std::string, std::string>>& fields) {
    if (static_cast<int>(level) < static_cast<int>(g_min_level.load(std::memory_order_relaxed))) {
        return;
    }

    const std::string ts = current_timestamp_iso();
    const char* lvl = level_str(level);
    std::ostringstream tid_oss;
    tid_oss << std::this_thread::get_id();

    if (g_format.load(std::memory_order_relaxed) == Format::Json) {
        nlohmann::json j;
        j["timestamp"] = ts;
        j["level"] = lvl;
        j["thread_id"] = tid_oss.str();
        j["message"] = std::string(message);
        if (!fields.empty()) {
            nlohmann::json f = nlohmann::json::object();
            for (const auto& [k, v] : fields) {
                f[k] = v;
            }
            j["fields"] = std::move(f);
        }
        std::lock_guard<std::mutex> lock(g_log_mutex);
        std::cerr << j.dump() << '\n';
        std::cerr.flush();
    } else {
        std::ostringstream line;
        line << ts << "  " << std::setw(5) << std::left << lvl
             << " ThreadId(" << tid_oss.str() << ") " << message;
        for (const auto& [k, v] : fields) {
            line << ' ' << k << '=' << v;
        }
        std::lock_guard<std::mutex> lock(g_log_mutex);
        std::cerr << line.str() << '\n';
        std::cerr.flush();
    }
}

} // namespace l4route::log
