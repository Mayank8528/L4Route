#include "proxy/dialer.hpp"
#include "common/logger.hpp"

#include <asio/steady_timer.hpp>
#include <atomic>
#include <chrono>

#ifdef _WIN32
#include <winsock2.h>
#include <mstcpip.h>
#endif

namespace l4route::proxy {

void configure_tcp_keepalive(asio::ip::tcp::socket& sock, uint64_t idle_secs, uint64_t interval_secs) {
    asio::error_code ec;
    sock.set_option(asio::socket_base::keep_alive(true), ec);
    sock.set_option(asio::ip::tcp::no_delay(true), ec);

#ifdef _WIN32
    tcp_keepalive ka{};
    ka.onoff = 1;
    ka.keepalivetime = static_cast<ULONG>(idle_secs * 1000);
    ka.keepaliveinterval = static_cast<ULONG>(interval_secs * 1000);
    DWORD bytes_returned = 0;
    WSAIoctl(sock.native_handle(), SIO_KEEPALIVE_VALS, &ka, sizeof(ka),
             nullptr, 0, &bytes_returned, nullptr, nullptr);
#else
    (void)idle_secs;
    (void)interval_secs;
#endif
}

void async_dial_backend(
    asio::io_context& io,
    const BackendAddr& backend_addr,
    DialConfig cfg,
    std::function<void(const asio::error_code&, std::shared_ptr<asio::ip::tcp::socket>, bool)> cb) {
    auto sock = std::make_shared<asio::ip::tcp::socket>(io);
    auto timer = std::make_shared<asio::steady_timer>(io);
    auto completed = std::make_shared<std::atomic<bool>>(false);

    timer->expires_after(std::chrono::milliseconds(cfg.dial_timeout_ms));
    timer->async_wait([sock, completed, cb, backend_addr](const asio::error_code& tec) {
        if (tec) return;
        if (!completed->exchange(true)) {
            asio::error_code cec;
            sock->close(cec);
            cb(asio::error::timed_out, nullptr, true);
        }
    });

    sock->async_connect(backend_addr.to_tcp_endpoint(),
        [sock, timer, completed, cfg, cb](const asio::error_code& ec) {
            if (!completed->exchange(true)) {
                asio::error_code tec;
                timer->cancel(tec);
                if (ec) {
                    asio::error_code cec;
                    sock->close(cec);
                    cb(ec, nullptr, false);
                    return;
                }
                if (cfg.enable_keepalive) {
                    configure_tcp_keepalive(*sock, cfg.keepalive_idle_secs, cfg.keepalive_interval_secs);
                }
                cb({}, sock, false);
            }
        });
}

} // namespace l4route::proxy
