#pragma once

#include "common/net_utils.hpp"
#include "config/types.hpp"
#include "health/registry.hpp"

#include <asio/io_context.hpp>
#include <asio/steady_timer.hpp>
#include <atomic>
#include <memory>
#include <vector>

namespace l4route::health {

class HealthChecker : public std::enable_shared_from_this<HealthChecker> {
public:
    HealthChecker(asio::io_context& io,
                  std::vector<BackendAddr> backends,
                  std::shared_ptr<HealthRegistry> registry,
                  config::HealthCheckConfig cfg);

    void start();
    void stop();

private:
    void schedule_next();
    void run_probes();
    void probe_tcp(BackendAddr addr);
    void probe_udp(BackendAddr addr);

    asio::io_context& io_;
    std::vector<BackendAddr> backends_;
    std::shared_ptr<HealthRegistry> registry_;
    config::HealthCheckConfig cfg_;
    asio::steady_timer timer_;
    std::atomic<bool> stopped_{false};
};

inline void report_connect_failure(const std::shared_ptr<HealthRegistry>& registry,
                                   const BackendAddr& backend) {
    if (registry) registry->report_failure(backend);
}

} // namespace l4route::health
