#pragma once

#include "common/net_utils.hpp"
#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace l4route::config {

enum class Strategy {
    RoundRobin,
    LeastConnections,
    Random,
    IpHash,
    RandomLeastConnections
};

enum class Protocol {
    Tcp,
    Udp,
    Both
};

inline std::string to_string(Strategy s) {
    switch (s) {
        case Strategy::RoundRobin: return "round_robin";
        case Strategy::LeastConnections: return "least_connections";
        case Strategy::Random: return "random";
        case Strategy::IpHash: return "ip_hash";
        case Strategy::RandomLeastConnections: return "random_least_connections";
    }
    return "round_robin";
}

inline std::string to_debug_name(Strategy s) {
    switch (s) {
        case Strategy::RoundRobin: return "RoundRobin";
        case Strategy::LeastConnections: return "LeastConnections";
        case Strategy::Random: return "Random";
        case Strategy::IpHash: return "IpHash";
        case Strategy::RandomLeastConnections: return "RandomLeastConnections";
    }
    return "RoundRobin";
}

inline std::string to_string(Protocol p) {
    switch (p) {
        case Protocol::Tcp: return "tcp";
        case Protocol::Udp: return "udp";
        case Protocol::Both: return "both";
    }
    return "tcp";
}

struct HealthCheckConfig {
    uint64_t interval_ms = 5000;
    size_t failure_threshold = 3;
    size_t recovery_threshold = 2;
    uint64_t dial_timeout_ms = 1000;
    Protocol protocol = Protocol::Tcp;
};

struct Limits {
    size_t max_connections_global = 1000;
    uint64_t idle_timeout_ms = 60000;
};

struct RateLimitConfig {
    bool enabled = true;
    size_t max_conns_per_ip = 50;
    uint64_t window_ms = 1000;
};

struct Pool {
    Strategy strategy = Strategy::RoundRobin;
    std::vector<BackendAddr> backends;
    HealthCheckConfig health_check;
};

struct Listener {
    std::string name;
    SocketAddr listen_addr;
    std::string pool;
    std::optional<std::unordered_map<std::string, std::string>> sni_rules;
    std::optional<size_t> max_connections;
    Protocol protocol = Protocol::Tcp;
    std::optional<RateLimitConfig> rate_limit;
};

struct BlacklistConfig {
    bool enabled = false;
    std::vector<std::string> ips;
    std::vector<std::string> countries;
};

struct WhitelistConfig {
    bool enabled = false;
    std::vector<std::string> ips;
    std::vector<std::string> countries;
};

struct AdminConfig {
    std::string bind = "127.0.0.1";
    uint16_t port = 9090;
    std::optional<std::string> api_key;
};

struct LogConfig {
    std::string format = "text";
};

struct Config {
    uint32_t config_version = 1;
    std::unordered_map<std::string, Pool> pools;
    std::vector<Listener> listeners;
    Limits limits;
    RateLimitConfig rate_limit;
    BlacklistConfig blacklist;
    WhitelistConfig whitelist;
    AdminConfig admin;
    LogConfig logging;
    std::string blocked_ips_path = "config/blocked_ips.json";
};

} // namespace l4route::config
