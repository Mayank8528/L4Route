#pragma once

#include "config/config.hpp"

#include <atomic>
#include <filesystem>
#include <functional>
#include <memory>
#include <thread>

namespace l4route::config {

class ConfigWatcher {
public:
    using ReloadCallback = std::function<void(const std::shared_ptr<const ValidatedConfig>&)>;

    ConfigWatcher(std::filesystem::path config_path,
                  std::shared_ptr<ConfigStore> store,
                  ReloadCallback on_reload);
    ~ConfigWatcher();

    void stop();

private:
    void run();

    std::filesystem::path config_path_;
    std::shared_ptr<ConfigStore> store_;
    ReloadCallback on_reload_;
    std::atomic<bool> stop_requested_{false};
    std::thread worker_;
};

} // namespace l4route::config
