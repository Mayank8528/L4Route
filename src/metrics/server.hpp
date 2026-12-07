#pragma once

#include "config/config.hpp"
#include "proxy/listener.hpp"

#include <httplib.h>
#include <memory>
#include <mutex>
#include <thread>

namespace l4route::metrics {

class AdminMetricsServer {
public:
    AdminMetricsServer(config::AdminConfig admin_cfg,
                       std::shared_ptr<config::ConfigStore> config_store,
                       std::shared_ptr<std::mutex> health_mutex,
                       std::shared_ptr<proxy::HealthMap> health_map);
    ~AdminMetricsServer();

    void start();
    void stop();

private:
    config::AdminConfig admin_cfg_;
    std::shared_ptr<config::ConfigStore> config_store_;
    std::shared_ptr<std::mutex> health_mutex_;
    std::shared_ptr<proxy::HealthMap> health_map_;
    std::unique_ptr<httplib::Server> server_;
    std::thread thread_;
};

} // namespace l4route::metrics
