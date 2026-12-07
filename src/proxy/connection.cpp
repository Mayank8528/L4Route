#include "proxy/connection.hpp"
#include "common/logger.hpp"
#include "metrics/metrics.hpp"

#include <asio/steady_timer.hpp>
#include <asio/write.hpp>
#include <array>
#include <atomic>
#include <chrono>

namespace l4route::proxy {

namespace {

class RelaySession : public std::enable_shared_from_this<RelaySession> {
public:
    RelaySession(asio::io_context& io,
                 std::shared_ptr<asio::ip::tcp::socket> client_sock,
                 std::shared_ptr<asio::ip::tcp::socket> backend_sock,
                 ConnCtx ctx,
                 config::Limits limits,
                 std::shared_ptr<loadbalancer::LoadBalancer> lb,
                 PermitGuard global_permit,
                 PermitGuard listener_permit)
        : client_(std::move(client_sock)),
          backend_(std::move(backend_sock)),
          ctx_(std::move(ctx)),
          limits_(limits),
          lb_(std::move(lb)),
          global_permit_(std::move(global_permit)),
          listener_permit_(std::move(listener_permit)),
          idle_timer_(io),
          start_time_(std::chrono::steady_clock::now()) {
        l4route::metrics::inc_active_connections();
        if (lb_) {
            lb_->on_connection_start(ctx_.backend);
        }
        l4route::loadbalancer::track_backend_service(ctx_.backend, ctx_.service);
    }

    ~RelaySession() {
        if (lb_) {
            lb_->on_connection_end(ctx_.backend);
        }
        l4route::metrics::dec_active_connections();

        const double dur_secs = std::chrono::duration<double>(
            std::chrono::steady_clock::now() - start_time_).count();
        l4route::metrics::observe_bytes("client_to_backend", c2b_bytes_.load(std::memory_order_relaxed));
        l4route::metrics::observe_bytes("backend_to_client", b2c_bytes_.load(std::memory_order_relaxed));
        l4route::metrics::observe_connection_duration(dur_secs);

        l4route::log::debug("connection closed", {
            {"conn_id", std::to_string(ctx_.conn_id)},
            {"client_bytes", std::to_string(c2b_bytes_.load(std::memory_order_relaxed))},
            {"backend_bytes", std::to_string(b2c_bytes_.load(std::memory_order_relaxed))}
        });
    }

    void start() {
        pump_c2b();
        pump_b2c();
        schedule_idle_check();
    }

private:
    void touch_activity() {
        auto ms = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - start_time_).count());
        last_activity_ms_.store(ms, std::memory_order_relaxed);
    }

    void schedule_idle_check() {
        if (closed_.load(std::memory_order_acquire)) return;
        const uint64_t now_ms = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - start_time_).count());
        const uint64_t last_ms = last_activity_ms_.load(std::memory_order_relaxed);
        const uint64_t idle_ms = (now_ms > last_ms) ? (now_ms - last_ms) : 0;

        if (idle_ms >= limits_.idle_timeout_ms) {
            l4route::log::warn("connection closed due to idle timeout", {
                {"conn_id", std::to_string(ctx_.conn_id)},
                {"timeout_ms", std::to_string(limits_.idle_timeout_ms)}
            });
            force_close();
            return;
        }

        const uint64_t remaining = limits_.idle_timeout_ms - idle_ms;
        idle_timer_.expires_after(std::chrono::milliseconds(remaining));
        auto self = shared_from_this();
        idle_timer_.async_wait([self](const asio::error_code& ec) {
            if (ec || self->closed_.load(std::memory_order_acquire)) return;
            self->schedule_idle_check();
        });
    }

    void pump_c2b() {
        auto self = shared_from_this();
        client_->async_read_some(asio::buffer(c2b_buf_),
            [self](const asio::error_code& ec, size_t n) {
                if (ec || n == 0) {
                    if (ec == asio::error::eof) {
                        asio::error_code sec;
                        self->backend_->shutdown(asio::ip::tcp::socket::shutdown_send, sec);
                    } else {
                        self->force_close();
                    }
                    self->on_half_done();
                    return;
                }
                self->touch_activity();
                self->c2b_bytes_.fetch_add(n, std::memory_order_relaxed);
                asio::async_write(*self->backend_, asio::buffer(self->c2b_buf_.data(), n),
                    [self](const asio::error_code& wec, size_t) {
                        if (wec) {
                            self->force_close();
                            self->on_half_done();
                            return;
                        }
                        self->touch_activity();
                        self->pump_c2b();
                    });
            });
    }

    void pump_b2c() {
        auto self = shared_from_this();
        backend_->async_read_some(asio::buffer(b2c_buf_),
            [self](const asio::error_code& ec, size_t n) {
                if (ec || n == 0) {
                    asio::error_code sec;
                    self->client_->shutdown(asio::ip::tcp::socket::shutdown_send, sec);
                    if (ec != asio::error::eof) {
                        self->force_close();
                    }
                    self->on_half_done();
                    return;
                }
                self->touch_activity();
                self->b2c_bytes_.fetch_add(n, std::memory_order_relaxed);
                asio::async_write(*self->client_, asio::buffer(self->b2c_buf_.data(), n),
                    [self](const asio::error_code& wec, size_t) {
                        if (wec) {
                            self->force_close();
                            self->on_half_done();
                            return;
                        }
                        self->touch_activity();
                        self->pump_b2c();
                    });
            });
    }

    void on_half_done() {
        if (active_halves_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            force_close();
        }
    }

    void force_close() {
        if (!closed_.exchange(true, std::memory_order_acq_rel)) {
            asio::error_code ec;
            idle_timer_.cancel(ec);
            client_->shutdown(asio::ip::tcp::socket::shutdown_send, ec);
            backend_->shutdown(asio::ip::tcp::socket::shutdown_send, ec);
            client_->close(ec);
            backend_->close(ec);
        }
    }

    std::shared_ptr<asio::ip::tcp::socket> client_;
    std::shared_ptr<asio::ip::tcp::socket> backend_;
    ConnCtx ctx_;
    config::Limits limits_;
    std::shared_ptr<loadbalancer::LoadBalancer> lb_;
    PermitGuard global_permit_;
    PermitGuard listener_permit_;
    asio::steady_timer idle_timer_;
    std::chrono::steady_clock::time_point start_time_;

    std::atomic<uint64_t> last_activity_ms_{0};
    std::atomic<uint64_t> c2b_bytes_{0};
    std::atomic<uint64_t> b2c_bytes_{0};
    std::atomic<int> active_halves_{2};
    std::atomic<bool> closed_{false};

    std::array<uint8_t, 16384> c2b_buf_{};
    std::array<uint8_t, 16384> b2c_buf_{};
};

} // namespace

void start_tcp_relay(
    asio::io_context& io,
    std::shared_ptr<asio::ip::tcp::socket> client_sock,
    std::shared_ptr<asio::ip::tcp::socket> backend_sock,
    ConnCtx ctx,
    config::Limits limits,
    std::shared_ptr<loadbalancer::LoadBalancer> lb,
    PermitGuard global_permit,
    PermitGuard listener_permit) {
    auto session = std::make_shared<RelaySession>(
        io, std::move(client_sock), std::move(backend_sock),
        std::move(ctx), limits, std::move(lb),
        std::move(global_permit), std::move(listener_permit));
    session->start();
}

} // namespace l4route::proxy
