#pragma once

#include "common/net_utils.hpp"
#include "config/types.hpp"
#include "loadbalancer/load_balancer.hpp"
#include "router/router.hpp"
#include "router/sni.hpp"

#include <atomic>
#include <filesystem>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

namespace l4route::config {

class ConfigError : public std::runtime_error {
public:
    enum class Kind { Io, Yaml, Validation };
    ConfigError(Kind k, const std::string& msg) : std::runtime_error(msg), kind_(k) {}
    Kind kind() const noexcept { return kind_; }
private:
    Kind kind_;
};

std::string expand_env_vars(const std::string& raw);
Config parse_yaml(const std::string& yaml_content);
Config load_from_file(const std::filesystem::path& path);
void validate_config(const Config& cfg);
std::string to_yaml(const Config& cfg);

class GatewayRouter final : public router::Router {
public:
    std::unordered_map<uint16_t, std::string> port_routes;
    std::unordered_map<uint16_t, router::SniRouter> sni_routes;

    std::optional<std::string> resolve(
        uint16_t local_port,
        const std::optional<std::string>& sni_hostname) const override;
};

struct ValidatedConfig {
    Config raw;
    std::shared_ptr<router::Router> router;
    std::unordered_map<std::string, std::shared_ptr<loadbalancer::LoadBalancer>> load_balancers;
    std::vector<IpNetworkRange> blacklist_ranges;
    std::vector<IpNetworkRange> whitelist_ranges;

    static std::shared_ptr<ValidatedConfig> create(Config raw_cfg);
};

/// Thread-safe holder equivalent to ArcSwap<ValidatedConfig>.
class ConfigStore {
public:
    explicit ConfigStore(std::shared_ptr<ValidatedConfig> initial)
        : current_(std::move(initial)) {}

    std::shared_ptr<const ValidatedConfig> load() const {
        std::shared_lock<std::shared_mutex> lock(mutex_);
        return current_;
    }

    void store(std::shared_ptr<ValidatedConfig> next) {
        std::unique_lock<std::shared_mutex> lock(mutex_);
        current_ = std::move(next);
    }

private:
    mutable std::shared_mutex mutex_;
    std::shared_ptr<ValidatedConfig> current_;
};

} // namespace l4route::config
