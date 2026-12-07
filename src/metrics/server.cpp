#include "metrics/server.hpp"
#include "admin/server.hpp"
#include "common/logger.hpp"
#include "metrics/metrics.hpp"

namespace l4route::metrics {

AdminMetricsServer::AdminMetricsServer(
    config::AdminConfig admin_cfg,
    std::shared_ptr<config::ConfigStore> config_store,
    std::shared_ptr<std::mutex> health_mutex,
    std::shared_ptr<proxy::HealthMap> health_map)
    : admin_cfg_(std::move(admin_cfg)),
      config_store_(std::move(config_store)),
      health_mutex_(std::move(health_mutex)),
      health_map_(std::move(health_map)),
      server_(std::make_unique<httplib::Server>()) {}

AdminMetricsServer::~AdminMetricsServer() {
    stop();
}

void AdminMetricsServer::start() {
    server_->Get("/metrics", [](const httplib::Request&, httplib::Response& res) {
        res.set_content(render_prometheus(), "text/plain; version=0.0.4");
    });

    server_->Get("/healthz", [](const httplib::Request&, httplib::Response& res) {
        res.status = 200;
        res.set_content(R"({"status":"alive"})", "application/json");
    });

    server_->Get("/readyz", [this](const httplib::Request&, httplib::Response& res) {
        bool any_healthy = false;
        if (config_store_ && health_mutex_ && health_map_) {
            auto cur = config_store_->load();
            std::lock_guard<std::mutex> lk(*health_mutex_);
            for (const auto& [pool_name, pool] : cur->raw.pools) {
                auto it = health_map_->find(pool_name);
                if (it != health_map_->end()) {
                    for (const auto& addr : pool.backends) {
                        if (it->second->is_healthy(addr)) {
                            any_healthy = true;
                            break;
                        }
                    }
                }
                if (any_healthy) break;
            }
        }
        res.status = any_healthy ? 200 : 503;
        res.set_content(any_healthy ? R"({"status":"ready"})" : R"({"status":"not_ready"})", "application/json");
    });

    l4route::admin::register_admin_routes(*server_, admin_cfg_.api_key);

    thread_ = std::thread([this]() {
        l4route::log::info("admin/metrics endpoint listening", {
            {"addr", admin_cfg_.bind + ":" + std::to_string(admin_cfg_.port)}
        });
        if (!server_->listen(admin_cfg_.bind, admin_cfg_.port)) {
            l4route::log::error("admin/metrics server failed to listen", {
                {"addr", admin_cfg_.bind + ":" + std::to_string(admin_cfg_.port)}
            });
        }
    });
}

void AdminMetricsServer::stop() {
    if (server_) {
        server_->stop();
    }
    if (thread_.joinable()) {
        thread_.join();
    }
}

} // namespace l4route::metrics
