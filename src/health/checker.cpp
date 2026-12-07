#include "health/checker.hpp"
#include "common/logger.hpp"

#include <asio/ip/tcp.hpp>
#include <asio/ip/udp.hpp>
#include <chrono>

namespace l4route::health {

HealthChecker::HealthChecker(asio::io_context& io,
                             std::vector<BackendAddr> backends,
                             std::shared_ptr<HealthRegistry> registry,
                             config::HealthCheckConfig cfg)
    : io_(io),
      backends_(std::move(backends)),
      registry_(std::move(registry)),
      cfg_(cfg),
      timer_(io) {}

void HealthChecker::start() {
    l4route::log::debug("starting active health checker loop", {
        {"interval_ms", std::to_string(cfg_.interval_ms)},
        {"backends", std::to_string(backends_.size())}
    });
    run_probes();
    schedule_next();
}

void HealthChecker::stop() {
    stopped_.store(true, std::memory_order_release);
    asio::error_code ec;
    timer_.cancel(ec);
}

void HealthChecker::schedule_next() {
    if (stopped_.load(std::memory_order_acquire)) return;
    timer_.expires_after(std::chrono::milliseconds(cfg_.interval_ms));
    auto self = shared_from_this();
    timer_.async_wait([self](const asio::error_code& ec) {
        if (ec || self->stopped_.load(std::memory_order_acquire)) return;
        self->run_probes();
        self->schedule_next();
    });
}

void HealthChecker::run_probes() {
    for (const auto& addr : backends_) {
        if (cfg_.protocol == config::Protocol::Udp) {
            probe_udp(addr);
        } else {
            probe_tcp(addr);
        }
    }
}

void HealthChecker::probe_tcp(BackendAddr addr) {
    auto sock = std::make_shared<asio::ip::tcp::socket>(io_);
    auto timeout_timer = std::make_shared<asio::steady_timer>(io_);
    auto done = std::make_shared<std::atomic<bool>>(false);
    auto self = shared_from_this();

    timeout_timer->expires_after(std::chrono::milliseconds(cfg_.dial_timeout_ms));
    timeout_timer->async_wait([sock, done, self, addr](const asio::error_code& ec) {
        if (ec) return;
        if (!done->exchange(true)) {
            asio::error_code close_ec;
            sock->close(close_ec);
            l4route::log::debug("Active health check timed out", {{"backend", addr.to_string()}});
            self->registry_->report_failure(addr);
        }
    });

    sock->async_connect(addr.to_tcp_endpoint(),
        [sock, timeout_timer, done, self, addr](const asio::error_code& ec) {
            if (!done->exchange(true)) {
                asio::error_code timer_ec;
                timeout_timer->cancel(timer_ec);
                asio::error_code close_ec;
                sock->close(close_ec);
                if (!ec) {
                    self->registry_->report_success(addr);
                } else {
                    l4route::log::debug("Active health check failed", {
                        {"backend", addr.to_string()},
                        {"error", ec.message()}
                    });
                    self->registry_->report_failure(addr);
                }
            }
        });
}

void HealthChecker::probe_udp(BackendAddr addr) {
    auto sock = std::make_shared<asio::ip::udp::socket>(io_);
    asio::error_code ec;
    auto ep = addr.to_udp_endpoint();
    sock->open(ep.protocol(), ec);
    if (ec) {
        registry_->report_failure(addr);
        return;
    }
    sock->connect(ep, ec);
    if (ec) {
        registry_->report_failure(addr);
        return;
    }

    auto send_buf = std::make_shared<std::array<uint8_t, 1>>(std::array<uint8_t, 1>{0x00});
    auto recv_buf = std::make_shared<std::array<uint8_t, 64>>();
    auto timeout_timer = std::make_shared<asio::steady_timer>(io_);
    auto done = std::make_shared<std::atomic<bool>>(false);
    auto self = shared_from_this();

    sock->async_send(asio::buffer(*send_buf),
        [sock, send_buf, recv_buf, timeout_timer, done, self, addr](const asio::error_code& send_ec, size_t) {
            if (send_ec) {
                if (!done->exchange(true)) {
                    asio::error_code tec;
                    timeout_timer->cancel(tec);
                    self->registry_->report_failure(addr);
                }
                return;
            }

            timeout_timer->expires_after(std::chrono::milliseconds(self->cfg_.dial_timeout_ms));
            timeout_timer->async_wait([sock, done, self, addr](const asio::error_code& tec) {
                if (tec) return;
                if (!done->exchange(true)) {
                    asio::error_code cec;
                    sock->close(cec);
                    // Timeout on recv is expected for silent/one-way UDP backends.
                    self->registry_->report_success(addr);
                }
            });

            sock->async_receive(asio::buffer(*recv_buf),
                [sock, recv_buf, timeout_timer, done, self, addr](const asio::error_code& rec_ec, size_t) {
                    if (!done->exchange(true)) {
                        asio::error_code tec;
                        timeout_timer->cancel(tec);
                        asio::error_code cec;
                        sock->close(cec);
                        if (!rec_ec) {
                            self->registry_->report_success(addr);
                        } else {
                            self->registry_->report_failure(addr);
                        }
                    }
                });
        });
}

} // namespace l4route::health
