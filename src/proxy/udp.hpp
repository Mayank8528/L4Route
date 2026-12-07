#pragma once

#include "config/config.hpp"
#include "health/registry.hpp"
#include "proxy/auto_blocker.hpp"
#include "proxy/listener.hpp"
#include "proxy/rate_limiter.hpp"
#include "proxy/semaphore.hpp"

#include <asio/io_context.hpp>
#include <asio/ip/udp.hpp>
#include <asio/steady_timer.hpp>
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>

namespace l4route::proxy {

class UdpListenerTask : public std::enable_shared_from_this<UdpListenerTask> {
public:
    UdpListenerTask(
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
    struct UdpSession : public std::enable_shared_from_this<UdpSession> {
        asio::ip::udp::endpoint client_ep;
        BackendAddr backend_addr;
        std::shared_ptr<asio::ip::udp::socket> backend_sock;
        std::shared_ptr<loadbalancer::LoadBalancer> lb;
        std::atomic<uint64_t> last_activity_epoch_ms{0};
        PermitGuard global_permit;
        PermitGuard listener_permit;
        std::array<uint8_t, 65535> recv_buf{};
        std::atomic<bool> closed{false};

        ~UdpSession();
        void start_b2c(std::shared_ptr<UdpListenerTask> parent);
        void send_to_backend(std::vector<uint8_t> data);
        void touch();
    };

    void do_recv();
    void schedule_reaper();
    void handle_packet(const asio::ip::udp::endpoint& client_ep, std::vector<uint8_t> packet);

    asio::io_context& io_;
    config::Listener listener_cfg_;
    asio::ip::udp::socket socket_;
    uint16_t bound_port_ = 0;
    std::shared_ptr<config::ConfigStore> config_store_;
    std::shared_ptr<health::BackendRegistry> global_registry_;
    std::shared_ptr<std::mutex> health_mutex_;
    std::shared_ptr<HealthMap> health_map_;
    std::shared_ptr<AsyncSemaphore> global_semaphore_;
    std::shared_ptr<AsyncSemaphore> listener_semaphore_;
    std::shared_ptr<RateLimiter> rate_limiter_;
    std::shared_ptr<AutoBlocker> auto_blocker_;

    std::shared_mutex sessions_mutex_;
    std::unordered_map<SocketAddr, std::shared_ptr<UdpSession>, SocketAddrHash> sessions_;

    asio::steady_timer reaper_timer_;
    std::array<uint8_t, 65535> recv_buf_{};
    asio::ip::udp::endpoint remote_ep_;
    std::atomic<bool> stopped_{false};
};

} // namespace l4route::proxy
