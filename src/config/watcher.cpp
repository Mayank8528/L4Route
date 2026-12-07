#include "config/watcher.hpp"
#include "admin/events.hpp"
#include "common/logger.hpp"

#include <chrono>
#include <fstream>
#include <sstream>

namespace l4route::config {

ConfigWatcher::ConfigWatcher(std::filesystem::path config_path,
                             std::shared_ptr<ConfigStore> store,
                             ReloadCallback on_reload)
    : config_path_(std::move(config_path)),
      store_(std::move(store)),
      on_reload_(std::move(on_reload)) {
    worker_ = std::thread([this]() { run(); });
}

ConfigWatcher::~ConfigWatcher() {
    stop();
}

void ConfigWatcher::stop() {
    stop_requested_.store(true, std::memory_order_release);
    if (worker_.joinable()) {
        worker_.join();
    }
}

void ConfigWatcher::run() {
    std::string last_content;
    std::filesystem::file_time_type last_mtime{};

    auto read_file_str = [&](std::string& out) -> bool {
        std::ifstream ifs(config_path_, std::ios::binary);
        if (!ifs.is_open()) return false;
        std::ostringstream oss;
        oss << ifs.rdbuf();
        out = oss.str();
        return true;
    };

    {
        std::error_code ec;
        last_mtime = std::filesystem::last_write_time(config_path_, ec);
        read_file_str(last_content);
    }

    while (!stop_requested_.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        if (stop_requested_.load(std::memory_order_acquire)) break;

        std::error_code ec;
        if (!std::filesystem::exists(config_path_, ec)) continue;

        auto mtime = std::filesystem::last_write_time(config_path_, ec);
        if (ec) continue;

        std::string new_content;
        if (!read_file_str(new_content)) continue;

        if (mtime != last_mtime || new_content != last_content) {
            // Brief debounce in case writer is mid-flush
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            read_file_str(new_content);
            last_mtime = std::filesystem::last_write_time(config_path_, ec);
            if (new_content == last_content) continue;
            last_content = new_content;

            l4route::log::info("Config file change detected, reloading...");
            try {
                Config new_cfg = parse_yaml(new_content);
                auto validated = ValidatedConfig::create(std::move(new_cfg));
                store_->store(std::move(validated));
                l4route::log::info("Config hot-reloaded successfully");
                l4route::admin::update_reload_status(true, std::nullopt);
                l4route::admin::log_event("INFO", std::nullopt, "Configuration hot-reloaded successfully");
                if (on_reload_) {
                    on_reload_(store_->load());
                }
            } catch (const std::exception& e) {
                l4route::log::error(std::string("Failed to validate new config (keeping previous configuration): ") + e.what());
                l4route::admin::update_reload_status(false, std::string(e.what()));
                l4route::admin::log_event("ERROR", std::nullopt,
                    std::string("Failed to validate new config (keeping previous config active): ") + e.what());
            }
        }
    }
}

} // namespace l4route::config
