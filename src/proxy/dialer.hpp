#pragma once

#include "common/net_utils.hpp"

#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <cstdint>
#include <functional>
#include <memory>

namespace l4route::proxy {

struct DialConfig {
    uint64_t dial_timeout_ms = 5000;
    bool enable_keepalive = true;
    uint64_t keepalive_idle_secs = 60;
    uint64_t keepalive_interval_secs = 10;
};

void configure_tcp_keepalive(asio::ip::tcp::socket& sock, uint64_t idle_secs, uint64_t interval_secs);

/// Asynchronously dial a backend with timeout and configure TCP keep-alive.
/// Callback receives (error_code, socket_ptr, timed_out).
void async_dial_backend(
    asio::io_context& io,
    const BackendAddr& backend_addr,
    DialConfig cfg,
    std::function<void(const asio::error_code&, std::shared_ptr<asio::ip::tcp::socket>, bool)> cb);

} // namespace l4route::proxy
