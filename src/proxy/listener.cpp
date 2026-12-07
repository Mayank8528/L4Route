#include "proxy/listener.hpp"
#include "admin/events.hpp"
#include "common/logger.hpp"
#include "metrics/metrics.hpp"
#include "proxy/connection.hpp"
#include "proxy/dialer.hpp"
#include "router/sni.hpp"

#include <asio/steady_timer.hpp>
#include <algorithm>
#include <chrono>

namespace l4route::proxy {

namespace {
std::atomic<uint64_t> g_conn_id{0};

uint64_t next_conn_id() {
    return g_conn_id.fetch_add(1, std::memory_order_relaxed) + 1;
}
} // namespace

TcpListenerTask::TcpListenerTask(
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
      acceptor_(io),
      config_store_(std::move(config_store)),
      global_registry_(std::move(global_registry)),
      health_mutex_(std::move(health_mutex)),
      health_map_(std::move(health_map)),
      global_semaphore_(std::move(global_semaphore)),
      listener_semaphore_(std::move(listener_semaphore)),
      rate_limiter_(std::move(rate_limiter)),
      auto_blocker_(std::move(auto_blocker)) {}

bool TcpListenerTask::bind(std::string& err_msg) {
    asio::error_code ec;
    auto ep = listener_cfg_.listen_addr.to_tcp_endpoint();
    acceptor_.open(ep.protocol(), ec);
    if (ec) {
        err_msg = "open failed: " + ec.message();
        return false;
    }
    acceptor_.set_option(asio::socket_base::reuse_address(true), ec);
    acceptor_.bind(ep, ec);
    if (ec) {
        err_msg = "bind failed: " + ec.message();
        return false;
    }
    acceptor_.listen(asio::socket_base::max_listen_connections, ec);
    if (ec) {
        err_msg = "listen failed: " + ec.message();
        return false;
    }
    return true;
}

void TcpListenerTask::start() {
    auto cfg = config_store_->load();
    l4route::log::info("TCP listener bound", {
        {"listener", listener_cfg_.name},
        {"addr", listener_cfg_.listen_addr.to_string()},
        {"pool", listener_cfg_.pool}
    });
    l4route::log::info("listener accept loop started", {
        {"listener", listener_cfg_.name},
        {"addr", listener_cfg_.listen_addr.to_string()},
        {"max_conns", std::to_string(cfg->raw.limits.max_connections_global)}
    });
    do_accept();
}

void TcpListenerTask::stop() {
    stopped_.store(true, std::memory_order_release);
    asio::error_code ec;
    acceptor_.close(ec);
}

void TcpListenerTask::do_accept() {
    if (stopped_.load(std::memory_order_acquire)) return;

    auto sock = std::make_shared<asio::ip::tcp::socket>(io_);
    auto self = shared_from_this();

    acceptor_.async_accept(*sock, [self, sock](const asio::error_code& ec) {
        if (self->stopped_.load(std::memory_order_acquire)) return;

        if (ec) {
            if (ec != asio::error::operation_aborted) {
                l4route::log::error("accept error", {{"error", ec.message()}});
            }
            auto pause = std::make_shared<asio::steady_timer>(self->io_);
            pause->expires_after(std::chrono::milliseconds(50));
            pause->async_wait([self, pause](const asio::error_code&) {
                self->do_accept();
            });
            return;
        }

        // Check global & per-listener capacity permits immediately (non-blocking backpressure)
        if (!self->global_semaphore_->try_acquire()) {
            l4route::metrics::inc_rejected_with_reason("global_capacity");
            asio::error_code cec;
            sock->close(cec);
            self->do_accept();
            return;
        }
        PermitGuard global_permit(self->global_semaphore_);

        PermitGuard listener_permit;
        if (self->listener_semaphore_) {
            if (!self->listener_semaphore_->try_acquire()) {
                l4route::metrics::inc_rejected_with_reason("listener_capacity");
                asio::error_code cec;
                sock->close(cec);
                self->do_accept();
                return;
            }
            listener_permit = PermitGuard(self->listener_semaphore_);
        }

        self->do_accept();
        self->handle_accepted(sock, std::move(global_permit), std::move(listener_permit));
    });
}

void TcpListenerTask::handle_accepted(
    std::shared_ptr<asio::ip::tcp::socket> client_sock,
    PermitGuard global_permit,
    PermitGuard listener_permit) {
    asio::error_code ec;
    auto remote_ep = client_sock->remote_endpoint(ec);
    if (ec) {
        client_sock->close(ec);
        return;
    }
    auto local_ep = client_sock->local_endpoint(ec);
    if (ec) {
        client_sock->close(ec);
        return;
    }

    SocketAddr client_addr{remote_ep.address(), remote_ep.port()};
    SocketAddr local_addr{local_ep.address(), local_ep.port()};
    const uint64_t conn_id = next_conn_id();

    configure_tcp_keepalive(*client_sock, 60, 10);

    const auto client_ip = client_addr.ip;

    // 1. AutoBlocker check
    if (auto_blocker_->check_blocked(client_ip)) {
        l4route::log::info("connection rejected: IP is auto-blocked", {
            {"conn_id", std::to_string(conn_id)},
            {"client_ip", client_ip.to_string()},
            {"reason", "auto_blocked"}
        });
        l4route::metrics::inc_rejected_with_reason("auto_blocked");
        l4route::admin::log_event("WARN", std::nullopt, "Connection rejected: IP " + client_ip.to_string() + " is auto-blocked");
        client_sock->close(ec);
        return;
    }

    // 2. Access Control checks (Blacklist & Whitelist)
    auto current_cfg = config_store_->load();
    if (current_cfg->raw.blacklist.enabled) {
        for (const auto& range : current_cfg->blacklist_ranges) {
            if (range.contains(client_ip)) {
                l4route::log::info("connection rejected: IP is blacklisted", {
                    {"conn_id", std::to_string(conn_id)},
                    {"client_ip", client_ip.to_string()},
                    {"reason", "blacklisted"}
                });
                l4route::metrics::inc_rejected_with_reason("blacklisted");
                l4route::admin::log_event("WARN", std::nullopt, "Connection rejected: IP " + client_ip.to_string() + " is blacklisted");
                client_sock->close(ec);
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
            l4route::log::info("connection rejected: IP is not whitelisted", {
                {"conn_id", std::to_string(conn_id)},
                {"client_ip", client_ip.to_string()},
                {"reason", "not_whitelisted"}
            });
            l4route::metrics::inc_rejected_with_reason("not_whitelisted");
            l4route::admin::log_event("WARN", std::nullopt, "Connection rejected: IP " + client_ip.to_string() + " is not whitelisted");
            client_sock->close(ec);
            return;
        }
    }

    // 3. Rate Limiter check
    if (!rate_limiter_->check_and_increment(client_ip)) {
        l4route::log::info("connection rejected: rate limit exceeded", {
            {"conn_id", std::to_string(conn_id)},
            {"client_ip", client_ip.to_string()},
            {"reason", "capacity_exceeded"}
        });
        l4route::metrics::inc_rejected_with_reason("capacity_exceeded");
        l4route::admin::log_event("WARN", std::nullopt, "Connection rejected: Rate limit exceeded for IP " + client_ip.to_string());
        auto_blocker_->record_violation(client_ip);
        client_sock->close(ec);
        return;
    }

    // Check if SNI rules exist for this local port
    bool has_sni = false;
    for (const auto& l : current_cfg->raw.listeners) {
        if (l.listen_addr.port == local_addr.port && l.sni_rules.has_value()) {
            has_sni = true;
            break;
        }
    }

    if (has_sni) {
        peek_sni_and_route(std::move(client_sock), conn_id, client_addr, local_addr,
                           std::move(global_permit), std::move(listener_permit));
    } else {
        route_and_dial(std::move(client_sock), conn_id, client_addr, local_addr, std::nullopt,
                       std::move(global_permit), std::move(listener_permit));
    }
}

void TcpListenerTask::peek_sni_and_route(
    std::shared_ptr<asio::ip::tcp::socket> client_sock,
    uint64_t conn_id,
    SocketAddr client_addr,
    SocketAddr local_addr,
    PermitGuard global_permit,
    PermitGuard listener_permit) {
    struct PeekState {
        std::array<uint8_t, 4096> buf{};
        std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
        asio::steady_timer timer;
        std::atomic<bool> done{false};
        PermitGuard g_permit;
        PermitGuard l_permit;

        PeekState(asio::io_context& io, PermitGuard gp, PermitGuard lp)
            : timer(io), g_permit(std::move(gp)), l_permit(std::move(lp)) {}
    };

    auto state = std::make_shared<PeekState>(io_, std::move(global_permit), std::move(listener_permit));
    auto self = shared_from_this();

    // Overall 2000ms SNI peek timeout
    state->timer.expires_after(std::chrono::milliseconds(2000));
    state->timer.async_wait([self, client_sock, conn_id, client_addr, local_addr, state](const asio::error_code& tec) {
        if (tec) return;
        if (!state->done.exchange(true)) {
            asio::error_code cec;
            client_sock->cancel(cec);
            self->route_and_dial(client_sock, conn_id, client_addr, local_addr, std::nullopt,
                                 std::move(state->g_permit), std::move(state->l_permit));
        }
    });

    auto attempt_peek = std::make_shared<std::function<void()>>();
    *attempt_peek = [self, client_sock, conn_id, client_addr, local_addr, state, attempt_peek]() {
        if (state->done.load(std::memory_order_acquire)) return;

        client_sock->async_receive(
            asio::buffer(state->buf),
            asio::socket_base::message_peek,
            [self, client_sock, conn_id, client_addr, local_addr, state, attempt_peek](
                const asio::error_code& ec, size_t n) {
                if (state->done.load(std::memory_order_acquire)) return;

                if (ec || n == 0) {
                    if (!state->done.exchange(true)) {
                        asio::error_code tec;
                        state->timer.cancel(tec);
                        self->route_and_dial(client_sock, conn_id, client_addr, local_addr, std::nullopt,
                                             std::move(state->g_permit), std::move(state->l_permit));
                    }
                    return;
                }

                if (n >= 5) {
                    if (state->buf[0] != 0x16) {
                        // Not a TLS Handshake record
                        if (!state->done.exchange(true)) {
                            asio::error_code tec;
                            state->timer.cancel(tec);
                            self->route_and_dial(client_sock, conn_id, client_addr, local_addr, std::nullopt,
                                                 std::move(state->g_permit), std::move(state->l_permit));
                        }
                        return;
                    }

                    const size_t record_len =
                        (static_cast<size_t>(state->buf[3]) << 8) | static_cast<size_t>(state->buf[4]);
                    const size_t expected_len = 5 + record_len;
                    if (n >= expected_len || expected_len > state->buf.size()) {
                        std::optional<std::string> sni;
                        if (n >= 43) {
                            sni = router::parse_sni_extension(state->buf.data(), n);
                            if (sni.has_value()) {
                                l4route::log::info("extracted SNI hostname successfully", {
                                    {"conn_id", std::to_string(conn_id)},
                                    {"sni", *sni}
                                });
                                l4route::admin::log_event("INFO", std::nullopt,
                                    "SNI Extracted: domain '" + *sni + "' from client " + client_addr.ip.to_string());
                            }
                        }
                        if (!state->done.exchange(true)) {
                            asio::error_code tec;
                            state->timer.cancel(tec);
                            self->route_and_dial(client_sock, conn_id, client_addr, local_addr, std::move(sni),
                                                 std::move(state->g_permit), std::move(state->l_permit));
                        }
                        return;
                    }
                }

                // Need more bytes for fragmented ClientHello
                if (std::chrono::steady_clock::now() - state->start >= std::chrono::milliseconds(2000)) {
                    if (!state->done.exchange(true)) {
                        asio::error_code tec;
                        state->timer.cancel(tec);
                        self->route_and_dial(client_sock, conn_id, client_addr, local_addr, std::nullopt,
                                             std::move(state->g_permit), std::move(state->l_permit));
                    }
                    return;
                }

                auto retry_timer = std::make_shared<asio::steady_timer>(self->io_);
                retry_timer->expires_after(std::chrono::milliseconds(10));
                retry_timer->async_wait([retry_timer, attempt_peek](const asio::error_code& rec) {
                    if (!rec) (*attempt_peek)();
                });
            });
    };

    (*attempt_peek)();
}

void TcpListenerTask::route_and_dial(
    std::shared_ptr<asio::ip::tcp::socket> client_sock,
    uint64_t conn_id,
    SocketAddr client_addr,
    SocketAddr local_addr,
    std::optional<std::string> sni_hostname,
    PermitGuard global_permit,
    PermitGuard listener_permit) {
    auto current_cfg = config_store_->load();
    auto service_opt = current_cfg->router->resolve(local_addr.port, sni_hostname);

    if (!service_opt.has_value()) {
        l4route::log::warn("no service resolved for port/sni, dropping", {
            {"conn_id", std::to_string(conn_id)},
            {"port", std::to_string(local_addr.port)},
            {"reason", "no_route_matched"}
        });
        l4route::admin::log_event("WARN", std::nullopt,
            "No service resolved for port " + std::to_string(local_addr.port));
        l4route::metrics::inc_rejected_with_reason("no_route_matched");
        asio::error_code cec;
        client_sock->close(cec);
        return;
    }

    const std::string service = *service_opt;
    if (sni_hostname.has_value()) {
        l4route::admin::log_event("INFO", service,
            "SNI Route Matched: domain '" + *sni_hostname + "' -> routed to pool '" + service + "'");
    } else {
        l4route::admin::log_event("INFO", service,
            "Port Route Matched: port " + std::to_string(local_addr.port) + " -> routed to pool '" + service + "'");
    }

    auto pool_it = current_cfg->raw.pools.find(service);
    auto lb_it = current_cfg->load_balancers.find(service);
    if (pool_it == current_cfg->raw.pools.end() || lb_it == current_cfg->load_balancers.end()) {
        l4route::metrics::inc_rejected_with_reason("no_route_matched");
        asio::error_code cec;
        client_sock->close(cec);
        return;
    }

    const size_t n_backends = pool_it->second.backends.size();
    const size_t max_attempts = std::min<size_t>(3, n_backends);
    if (max_attempts == 0) {
        l4route::metrics::inc_rejected_with_reason("pool_exhausted");
        asio::error_code cec;
        client_sock->close(cec);
        return;
    }

    auto failed_backends = std::make_shared<std::vector<BackendAddr>>();
    try_dial_attempt(std::move(client_sock), conn_id, client_addr, local_addr,
                     service, current_cfg, failed_backends, 1, max_attempts,
                     std::move(global_permit), std::move(listener_permit));
}

void TcpListenerTask::try_dial_attempt(
    std::shared_ptr<asio::ip::tcp::socket> client_sock,
    uint64_t conn_id,
    SocketAddr client_addr,
    SocketAddr local_addr,
    std::string service,
    std::shared_ptr<const config::ValidatedConfig> current_cfg,
    std::shared_ptr<std::vector<BackendAddr>> failed_backends,
    size_t attempt,
    size_t max_attempts,
    PermitGuard global_permit,
    PermitGuard listener_permit) {
    if (attempt > max_attempts) {
        l4route::log::warn("all connect attempts failed or no healthy backends left, rejecting", {
            {"conn_id", std::to_string(conn_id)},
            {"service", service},
            {"reason", "pool_exhausted"}
        });
        l4route::metrics::inc_rejected_with_reason("pool_exhausted");
        asio::error_code cec;
        client_sock->close(cec);
        return;
    }

    auto pool_it = current_cfg->raw.pools.find(service);
    auto lb_it = current_cfg->load_balancers.find(service);
    if (pool_it == current_cfg->raw.pools.end() || lb_it == current_cfg->load_balancers.end()) {
        l4route::metrics::inc_rejected_with_reason("pool_exhausted");
        asio::error_code cec;
        client_sock->close(cec);
        return;
    }

    std::vector<BackendAddr> candidates;
    for (const auto& b : pool_it->second.backends) {
        if (std::find(failed_backends->begin(), failed_backends->end(), b) == failed_backends->end()) {
            candidates.push_back(b);
        }
    }

    std::shared_ptr<health::HealthRegistry> reg;
    {
        std::lock_guard<std::mutex> lock(*health_mutex_);
        auto hit = health_map_->find(service);
        if (hit != health_map_->end()) {
            reg = hit->second;
        }
    }
    const health::BackendRegistry& reg_ref = reg ? *reg : *global_registry_;

    auto lb = lb_it->second;
    auto picked = lb->pick(service, candidates, reg_ref, client_addr.ip);
    if (!picked.has_value()) {
        if (!candidates.empty()) {
            l4route::log::warn("all backends in pool are Down", {
                {"conn_id", std::to_string(conn_id)},
                {"service", service}
            });
        }
        l4route::metrics::inc_rejected_with_reason("pool_exhausted");
        asio::error_code cec;
        client_sock->close(cec);
        return;
    }

    const BackendAddr backend = *picked;
    l4route::log::info("dialing backend", {
        {"conn_id", std::to_string(conn_id)},
        {"backend", backend.to_string()},
        {"attempt", std::to_string(attempt)}
    });
    l4route::admin::log_event("INFO", service, "Dialing backend " + backend.to_string() + " for pool '" + service + "'");

    DialConfig dcfg;
    dcfg.dial_timeout_ms = std::min<uint64_t>(current_cfg->raw.limits.idle_timeout_ms, 5000);
    dcfg.enable_keepalive = true;

    const auto dial_start = std::chrono::steady_clock::now();
    auto self = shared_from_this();

    // Move permits into shared wrapper so lambda is copyable for std::function
    struct SharedPermits {
        PermitGuard global_p;
        PermitGuard listener_p;
    };
    auto sp = std::make_shared<SharedPermits>(SharedPermits{std::move(global_permit), std::move(listener_permit)});

    async_dial_backend(io_, backend, dcfg,
        [self, client_sock, conn_id, client_addr, local_addr, service, current_cfg,
         failed_backends, attempt, max_attempts, backend, reg, lb, dial_start, sp](
            const asio::error_code& ec, std::shared_ptr<asio::ip::tcp::socket> backend_sock, bool timed_out) {
            if (!ec && backend_sock) {
                const double dial_secs = std::chrono::duration<double>(
                    std::chrono::steady_clock::now() - dial_start).count();
                l4route::metrics::observe_dial_duration(dial_secs);
                if (reg) reg->report_success(backend);

                ConnCtx ctx{
                    conn_id,
                    client_addr,
                    local_addr,
                    service,
                    backend,
                    reg ? reg : self->global_registry_
                };

                start_tcp_relay(
                    self->io_,
                    client_sock,
                    std::move(backend_sock),
                    std::move(ctx),
                    current_cfg->raw.limits,
                    lb,
                    std::move(sp->global_p),
                    std::move(sp->listener_p));
            } else {
                const char* reason = timed_out ? "dial_timeout" : "connection_failed";
                l4route::log::error("failed to connect to backend, trying next", {
                    {"conn_id", std::to_string(conn_id)},
                    {"backend", backend.to_string()},
                    {"error", ec.message()},
                    {"reason", reason}
                });
                if (reg) {
                    reg->report_failure(backend);
                }
                l4route::metrics::inc_connect_error_with_reason(reason);
                failed_backends->push_back(backend);

                self->try_dial_attempt(
                    client_sock, conn_id, client_addr, local_addr,
                    service, current_cfg, failed_backends,
                    attempt + 1, max_attempts,
                    std::move(sp->global_p), std::move(sp->listener_p));
            }
        });
}

} // namespace l4route::proxy
