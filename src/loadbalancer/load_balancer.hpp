#pragma once

#include "common/net_utils.hpp"
#include "health/registry.hpp"

#include <asio/ip/address.hpp>
#include <atomic>
#include <memory>
#include <optional>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace l4route::loadbalancer {

std::unordered_map<BackendAddr, size_t, SocketAddrHash> snapshot_active_connections();
void track_backend_service(const BackendAddr& backend, const std::string& service);
std::optional<std::string> get_backend_service(const BackendAddr& backend);

class LoadBalancer {
public:
    virtual ~LoadBalancer() = default;

    virtual std::optional<BackendAddr> pick(
        const std::string& service_id,
        const std::vector<BackendAddr>& backends,
        const health::BackendRegistry& registry,
        const std::optional<asio::ip::address>& client_ip) = 0;

    void on_connection_start(const BackendAddr& backend);
    void on_connection_end(const BackendAddr& backend);
    size_t get_active_connections(const BackendAddr& backend) const;
};

class FirstBackend final : public LoadBalancer {
public:
    std::optional<BackendAddr> pick(
        const std::string& service_id,
        const std::vector<BackendAddr>& backends,
        const health::BackendRegistry& registry,
        const std::optional<asio::ip::address>& client_ip) override;
};

class RoundRobin final : public LoadBalancer {
public:
    std::optional<BackendAddr> pick(
        const std::string& service_id,
        const std::vector<BackendAddr>& backends,
        const health::BackendRegistry& registry,
        const std::optional<asio::ip::address>& client_ip) override;

private:
    std::shared_ptr<std::atomic<size_t>> get_counter(const std::string& service_id);

    mutable std::shared_mutex mutex_;
    std::unordered_map<std::string, std::shared_ptr<std::atomic<size_t>>> counters_;
};

class LeastConnections final : public LoadBalancer {
public:
    std::optional<BackendAddr> pick(
        const std::string& service_id,
        const std::vector<BackendAddr>& backends,
        const health::BackendRegistry& registry,
        const std::optional<asio::ip::address>& client_ip) override;
};

class IpHash final : public LoadBalancer {
public:
    std::optional<BackendAddr> pick(
        const std::string& service_id,
        const std::vector<BackendAddr>& backends,
        const health::BackendRegistry& registry,
        const std::optional<asio::ip::address>& client_ip) override;
};

class Random final : public LoadBalancer {
public:
    std::optional<BackendAddr> pick(
        const std::string& service_id,
        const std::vector<BackendAddr>& backends,
        const health::BackendRegistry& registry,
        const std::optional<asio::ip::address>& client_ip) override;
};

class RandomLeastConnections final : public LoadBalancer {
public:
    std::optional<BackendAddr> pick(
        const std::string& service_id,
        const std::vector<BackendAddr>& backends,
        const health::BackendRegistry& registry,
        const std::optional<asio::ip::address>& client_ip) override;
};

} // namespace l4route::loadbalancer
