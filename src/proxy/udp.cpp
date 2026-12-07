#include "proxy/udp.hpp"
#include "admin/events.hpp"
#include "common/logger.hpp"
#include "metrics/metrics.hpp"

#include <algorithm>

namespace l4route::proxy {

namespace {
uint64_t now_epoch_ms() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
}
} // namespace

UdpListenerTask::UdpSession::~UdpSession() {
    closed.store(true, std::memory_order_release);
    asio::error_code ec;
    if (backend_sock) {
        backend_sock->close(ec);
    }
    if (lb) {
        lb->on_connection_end(backend_addr);
    }
    l4route::metrics::dec_active_connections();
}

void UdpListenerTask::UdpSession::touch() {
    last_activity_epoch_ms.store(now_epoch_ms(), std::memory_order_relaxed);
}

void UdpListenerTask::UdpSession::send_to_backend(std::vector<uint8_t> data) {
    if (closed.load(std::memory_order_acquire) || !backend_sock) return;
    auto buf = std::make_shared<std::vector<uint8_t>>(std::move(data));
    auto self = shared_from_this();
    backend_sock->async_send(asio::buffer(*buf),
        [self, buf](const asio::error_code& ec, size_t n) {
            if (ec) {
                l4route::log::debug("Failed to send packet to UDP backend", {
                    {"backend", self->backend_addr.to_string()},
                    {"error", ec.message()}
                });
            } else {
                l4route::metrics::observe_bytes("client_to_backend", n);
                l4route::admin::log_event("INFO", std::nullopt,
                    "UDP Datagram Proxied: " + std::to_string(n) + " bytes client " +
                    self->client_ep.address().to_string() + ":" + std::to_string(self->client_ep.port()) +
                    " -> backend " + self->backend_addr.to_string());
            }
        });
}

void UdpListenerTask::UdpSession::start_b2c(std::shared_ptr<UdpListenerTask> parent) {
    if (closed.load(std::memory_order_acquire) || parent->stopped_.load(std::memory_order_acquire)) return;
    auto self = shared_from_this();
    backend_sock->async_receive(asio::buffer(recv_buf),
        [self, parent](const asio::error_code& ec, size_t n) {
            if (ec || self->closed.load(std::memory_order_acquire) ||
                parent->stopped_.load(std::memory_order_acquire)) {
                return;
            }
            self->touch();
            auto pkt = std::make_shared<std::vector<uint8_t>>(self->recv_buf.begin(), self->recv_buf.begin() + n);
            parent->socket_.async_send_to(asio::buffer(*pkt), self->client_ep,
                [self, pkt](const asio::error_code& sec, size_t sent) {
                    if (!sec) {
                        l4route::metrics::observe_bytes("backend_to_client", sent);
                    }
                });
            self->start_b2c(parent);
        });
}

UdpListenerTask::UdpListenerTask(
    asio::io_context& io,
    config::Listener listener_cfg,
    std::shared_ptr<config::ConfigStore> config_store,
    std::shared_ptr<health::BackendRegistry> global_registry,
    std::shared_ptr<std::mutex> health_mutex,
    std::shared_ptr<HealthMap> health_map,
    std::shared_ptr<AsyncSemaphore> global_semaphore,
    std::shared_ptr<AsyncSemaphore> listener_semaphore,
    std::shared_ptr<RateLimiter> rate_limiter,
    std::shared_ptr<AutoBlocker> auto_blocker)
    : io_(io),
      listener_cfg_(std::move(listener_cfg)),
      socket_(io),
      config_store_(std::move(config_store)),
      global_registry_(std::move(global_registry)),
      health_mutex_(std::move(health_mutex)),
      health_map_(std::move(health_map)),
      global_semaphore_(std::move(global_semaphore)),
      listener_semaphore_(std::move(listener_semaphore)),
      rate_limiter_(std::move(rate_limiter)),
      auto_blocker_(std::move(auto_blocker)),
      reaper_timer_(io) {}

bool UdpListenerTask::bind(std::string& err_msg) {
    asio::error_code ec;
    auto ep = listener_cfg_.listen_addr.to_udp_endpoint();
    socket_.open(ep.protocol(), ec);
    if (ec) {
        err_msg = "UDP open failed: " + ec.message();
        return false;
    }
    socket_.set_option(asio::socket_base::reuse_address(true), ec);
    socket_.bind(ep, ec);
    if (ec) {
        err_msg = "UDP bind failed: " + ec.message();
        return false;
    }
    auto local_ep = socket_.local_endpoint(ec);
    bound_port_ = ec ? listener_cfg_.listen_addr.port : local_ep.port();
    return true;
}

void UdpListenerTask::start() {
    l4route::log::info("UDP listener bound", {
        {"listener", listener_cfg_.name},
        {"addr", listener_cfg_.listen_addr.to_string()},
        {"pool", listener_cfg_.pool}
    });
    l4route::log::info("UDP listener accept loop started", {
        {"listener", listener_cfg_.name},
        {"addr", listener_cfg_.listen_addr.to_string()}
    });
    schedule_reaper();
    do_recv();
}

void UdpListenerTask::stop() {
    stopped_.store(true, std::memory_order_release);
    asio::error_code ec;
    reaper_timer_.cancel(ec);
    socket_.close(ec);
    std::unique_lock<std::shared_mutex> lock(sessions_mutex_);
    sessions_.clear();
}

void UdpListenerTask::schedule_reaper() {
    if (stopped_.load(std::memory_order_acquire)) return;

    auto cfg = config_store_->load();
    uint64_t idle_ms = cfg->raw.limits.idle_timeout_ms;
    uint64_t poll_ms = std::clamp<uint64_t>(idle_ms / 4, 50, 2000);

    reaper_timer_.expires_after(std::chrono::milliseconds(poll_ms));
    auto self = shared_from_this();
    reaper_timer_.async_wait([self](const asio::error_code& ec) {
        if (ec || self->stopped_.load(std::memory_order_acquire)) return;

        auto cur_cfg = self->config_store_->load();
        const uint64_t timeout_ms = cur_cfg->raw.limits.idle_timeout_ms;
        const uint64_t now_ms = now_epoch_ms();

        std::vector<SocketAddr> expired;
        {
            std::shared_lock<std::shared_mutex> rlock(self->sessions_mutex_);
            for (const auto& [addr, sess] : self->sessions_) {
                uint64_t last = sess->last_activity_epoch_ms.load(std::memory_order_relaxed);
                if (now_ms >= last && (now_ms - last) >= timeout_ms) {
                    expired.push_back(addr);
                }
            }
        }

        if (!expired.empty()) {
            std::unique_lock<std::shared_mutex> wlock(self->sessions_mutex_);
            for (const auto& addr : expired) {
                auto it = self->sessions_.find(addr);
                if (it != self->sessions_.end()) {
                    auto baddr = it->second->backend_addr;
                    self->sessions_.erase(it);
                    l4route::log::debug("UDP session expired due to idle timeout", {
                        {"client", addr.to_string()},
                        {"backend", baddr.to_string()}
                    });
                    l4route::admin::log_event("INFO", std::nullopt,
                        "UDP Session Expired (Idle Timeout): client " + addr.to_string() + " -> backend " + baddr.to_string());
                }
            }
        }

        self->schedule_reaper();
    });
}

void UdpListenerTask::do_recv() {
    if (stopped_.load(std::memory_order_acquire)) return;
    auto self = shared_from_this();
    socket_.async_receive_from(asio::buffer(recv_buf_), remote_ep_,
        [self](const asio::error_code& ec, size_t n) {
            if (self->stopped_.load(std::memory_order_acquire)) return;
            if (ec) {
                if (ec != asio::error::operation_aborted) {
                    l4route::log::debug("UDP listener recv_from error", {{"error", ec.message()}});
                }
                return;
            }
            std::vector<uint8_t> pkt(self->recv_buf_.begin(), self->recv_buf_.begin() + n);
            auto ep = self->remote_ep_;
            self->do_recv();
            self->handle_packet(ep, std::move(pkt));
        });
}

void UdpListenerTask::handle_packet(const asio::ip::udp::endpoint& client_ep, std::vector<uint8_t> packet) {
    SocketAddr client_addr{client_ep.address(), client_ep.port()};

    std::shared_ptr<UdpSession> existing;
    {
        std::shared_lock<std::shared_mutex> rlock(sessions_mutex_);
        auto it = sessions_.find(client_addr);
        if (it != sessions_.end()) existing = it->second;
    }

    if (existing) {
        existing->touch();
        existing->send_to_backend(std::move(packet));
        return;
    }

    const auto client_ip = client_addr.ip;

    // 1. AutoBlocker
    if (auto_blocker_->check_blocked(client_ip)) {
        l4route::metrics::inc_rejected_with_reason("auto_blocked");
        return;
    }

    // 2. Blacklist / Whitelist
    auto current_cfg = config_store_->load();
    if (current_cfg->raw.blacklist.enabled) {
        for (const auto& range : current_cfg->blacklist_ranges) {
            if (range.contains(client_ip)) {
                l4route::metrics::inc_rejected_with_reason("blacklisted");
                l4route::admin::log_event("WARN", std::nullopt, "UDP Packet Rejected: IP " + client_ip.to_string() + " is blacklisted");
                return;
            }
        }
    }
    if (current_cfg->raw.whitelist.enabled) {
        bool allowed = false;
        for (const auto& range : current_cfg->whitelist_ranges) {
            if (range.contains(client_ip)) {
                allowed = true;
                break;
            }
        }
        if (!allowed) {
            l4route::metrics::inc_rejected_with_reason("not_whitelisted");
            return;
        }
    }

    // 3. Rate Limiter
    if (!rate_limiter_->check_and_increment(client_ip)) {
        l4route::metrics::inc_rejected_with_reason("capacity_exceeded");
        l4route::admin::log_event("WARN", std::nullopt, "UDP Packet Rejected: Rate limit exceeded for IP " + client_ip.to_string());
        auto_blocker_->record_violation(client_ip);
        return;
    }

    // 4. Capacity permits
    if (!global_semaphore_->try_acquire()) {
        l4route::metrics::inc_rejected_with_reason("global_capacity");
        return;
    }
    PermitGuard global_permit(global_semaphore_);

    PermitGuard listener_permit;
    if (listener_semaphore_) {
        if (!listener_semaphore_->try_acquire()) {
            l4route::metrics::inc_rejected_with_reason("listener_capacity");
            return;
        }
        listener_permit = PermitGuard(listener_semaphore_);
    }

    // 5. Route & Load Balance
    auto service_opt = current_cfg->router->resolve(bound_port_, std::nullopt);
    if (!service_opt) return;
    const std::string& service_id = *service_opt;

    auto pool_it = current_cfg->raw.pools.find(service_id);
    auto lb_it = current_cfg->load_balancers.find(service_id);
    if (pool_it == current_cfg->raw.pools.end() || lb_it == current_cfg->load_balancers.end()) return;

    std::shared_ptr<health::HealthRegistry> reg;
    {
        std::lock_guard<std::mutex> lock(*health_mutex_);
        auto hit = health_map_->find(service_id);
        if (hit != health_map_->end()) reg = hit->second;
    }
    const health::BackendRegistry& reg_ref = reg ? *reg : *global_registry_;

    auto lb = lb_it->second;
    auto picked = lb->pick(service_id, pool_it->second.backends, reg_ref, client_ip);
    if (!picked) return;

    const BackendAddr backend_addr = *picked;
    auto backend_sock = std::make_shared<asio::ip::udp::socket>(io_);
    asio::error_code ec;
    auto bep = backend_addr.to_udp_endpoint();
    backend_sock->open(bep.protocol(), ec);
    if (ec) return;
    backend_sock->connect(bep, ec);
    if (ec) return;

    auto session = std::make_shared<UdpSession>();
    session->client_ep = client_ep;
    session->backend_addr = backend_addr;
    session->backend_sock = std::move(backend_sock);
    session->lb = lb;
    session->global_permit = std::move(global_permit);
    session->listener_permit = std::move(listener_permit);
    session->touch();

    lb->on_connection_start(backend_addr);
    l4route::loadbalancer::track_backend_service(backend_addr, service_id);
    l4route::metrics::inc_active_connections();
    l4route::admin::log_event("INFO", service_id,
        "UDP Virtual Session Established: client " + client_addr.to_string() +
        " -> backend " + backend_addr.to_string());

    {
        std::unique_lock<std::shared_mutex> wlock(sessions_mutex_);
        sessions_[client_addr] = session;
    }

    session->start_b2c(shared_from_this());
    session->send_to_backend(std::move(packet));
}

} // namespace l4route::proxy
