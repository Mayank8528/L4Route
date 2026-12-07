#pragma once

#include "config/config.hpp"
#include "health/registry.hpp"
#include "proxy/auto_blocker.hpp"
#include "proxy/rate_limiter.hpp"
#include "proxy/semaphore.hpp"

#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

namespace l4route::proxy {

using HealthMap = std::unordered_map<std::string, std::shared_ptr<health::HealthRegistry>>;

class TcpListenerTask : public std::enable_shared_from_this<TcpListenerTask> {
public:
    TcpListenerTask(
        asio::io_context& io,
        config::Listener listener_cfg,
        std::shared_ptr<config::ConfigStore> config_store,
        std::shared_ptr<health::BackendRegistry> global_registry,
        std::shared_ptr<std::mutex> health_mutex,
        std::shared_ptr<HealthMap> health_map,
        std::shared_ptr<AsyncSemaphore> global_semaphore,
        std::shared_ptr<AsyncSemaphore> listener_semaphore,
        std::shared_ptr<RateLimiter> rate_limiter,
        std::shared_ptr<AutoBlocker> auto_blocker);

    bool bind(std::string& err_msg);
    void start();
    void stop();

    const config::Listener& config() const noexcept { return listener_cfg_; }

private:
    void do_accept();
    void handle_accepted(std::shared_ptr<asio::ip::tcp::socket> client_sock,
                         PermitGuard global_permit,
                         PermitGuard listener_permit);
    void peek_sni_and_route(std::shared_ptr<asio::ip::tcp::socket> client_sock,
                            uint64_t conn_id,
                            SocketAddr client_addr,
                            SocketAddr local_addr,
                            PermitGuard global_permit,
                            PermitGuard listener_permit);
    void route_and_dial(std::shared_ptr<asio::ip::tcp::socket> client_sock,
                        uint64_t conn_id,
                        SocketAddr client_addr,
                        SocketAddr local_addr,
                        std::optional<std::string> sni_hostname,
                        PermitGuard global_permit,
                        PermitGuard listener_permit);
    void try_dial_attempt(std::shared_ptr<asio::ip::tcp::socket> client_sock,
                          uint64_t conn_id,
                          SocketAddr client_addr,
                          SocketAddr local_addr,
                          std::string service,
                          std::shared_ptr<const config::ValidatedConfig> current_cfg,
                          std::shared_ptr<std::vector<BackendAddr>> failed_backends,
                          size_t attempt,
                          size_t max_attempts,
                          PermitGuard global_permit,
                          PermitGuard listener_permit);

    asio::io_context& io_;
    config::Listener listener_cfg_;
    asio::ip::tcp::acceptor acceptor_;
    std::shared_ptr<config::ConfigStore> config_store_;
    std::shared_ptr<health::BackendRegistry> global_registry_;
    std::shared_ptr<std::mutex> health_mutex_;
    std::shared_ptr<HealthMap> health_map_;
    std::shared_ptr<AsyncSemaphore> global_semaphore_;
    std::shared_ptr<AsyncSemaphore> listener_semaphore_;
    std::shared_ptr<RateLimiter> rate_limiter_;
    std::shared_ptr<AutoBlocker> auto_blocker_;
    std::atomic<bool> stopped_{false};
};

} // namespace l4route::proxy
