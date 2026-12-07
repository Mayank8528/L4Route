#pragma once

#include "common/net_utils.hpp"
#include "config/types.hpp"
#include "health/registry.hpp"
#include "loadbalancer/load_balancer.hpp"
#include "proxy/semaphore.hpp"

#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace l4route::proxy {

struct ConnCtx {
    uint64_t conn_id = 0;
    SocketAddr client_addr;
    SocketAddr local_addr;
    std::string service;
    BackendAddr backend;
    std::shared_ptr<health::HealthRegistry> health_registry;
};

void start_tcp_relay(
    asio::io_context& io,
    std::shared_ptr<asio::ip::tcp::socket> client_sock,
    std::shared_ptr<asio::ip::tcp::socket> backend_sock,
    ConnCtx ctx,
    config::Limits limits,
    std::shared_ptr<loadbalancer::LoadBalancer> lb,
    PermitGuard global_permit,
    PermitGuard listener_permit);

} // namespace l4route::proxy
