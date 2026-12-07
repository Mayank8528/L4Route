#include "config/config.hpp"
#include "geoip/geoip.hpp"

#include <cstdlib>
#include <fstream>
#include <set>
#include <sstream>
#include <yaml-cpp/yaml.h>

namespace l4route::config {

namespace {

Strategy parse_strategy(const std::string& s) {
    if (s == "round_robin") return Strategy::RoundRobin;
    if (s == "least_connections") return Strategy::LeastConnections;
    if (s == "random") return Strategy::Random;
    if (s == "ip_hash") return Strategy::IpHash;
    if (s == "random_least_connections") return Strategy::RandomLeastConnections;
    throw ConfigError(ConfigError::Kind::Yaml, "unknown load-balancing strategy: '" + s + "'");
}

Protocol parse_protocol(const std::string& s) {
    if (s == "tcp") return Protocol::Tcp;
    if (s == "udp") return Protocol::Udp;
    if (s == "both") return Protocol::Both;
    throw ConfigError(ConfigError::Kind::Yaml, "unknown protocol: '" + s + "'");
}

RateLimitConfig parse_rate_limit(const YAML::Node& node) {
    RateLimitConfig rl;
    if (!node || node.IsNull()) return rl;
    if (!node.IsMap()) throw ConfigError(ConfigError::Kind::Yaml, "rate_limit must be a map");
    if (node["enabled"]) rl.enabled = node["enabled"].as<bool>();
    if (node["max_conns_per_ip"]) rl.max_conns_per_ip = node["max_conns_per_ip"].as<size_t>();
    if (node["window_ms"]) rl.window_ms = node["window_ms"].as<uint64_t>();
    return rl;
}

} // namespace

std::string expand_env_vars(const std::string& raw) {
    std::string result;
    result.reserve(raw.size());
    size_t pos = 0;

    while (pos < raw.size()) {
        auto start_idx = raw.find("${", pos);
        if (start_idx == std::string::npos) {
            result.append(raw, pos, raw.size() - pos);
            break;
        }
        result.append(raw, pos, start_idx - pos);
        size_t after_start = start_idx + 2;
        auto end_idx = raw.find('}', after_start);
        if (end_idx == std::string::npos) {
            result.append("${");
            pos = after_start;
            continue;
        }
        std::string expr = raw.substr(after_start, end_idx - after_start);
        std::string var_name = expr;
        std::optional<std::string> def_val;
        auto sep = expr.find(":-");
        if (sep != std::string::npos) {
            var_name = expr.substr(0, sep);
            def_val = expr.substr(sep + 2);
        }
        const char* env_v = std::getenv(var_name.c_str());
        if (env_v != nullptr) {
            result.append(env_v);
        } else if (def_val.has_value()) {
            result.append(*def_val);
        }
        pos = end_idx + 1;
    }
    return result;
}

Config parse_yaml(const std::string& yaml_content) {
    std::string expanded = expand_env_vars(yaml_content);
    YAML::Node root;
    try {
        root = YAML::Load(expanded);
    } catch (const YAML::Exception& e) {
        throw ConfigError(ConfigError::Kind::Yaml, std::string("failed to parse YAML: ") + e.what());
    }

    if (!root || !root.IsMap()) {
        throw ConfigError(ConfigError::Kind::Yaml, "failed to parse YAML: root document must be a mapping");
    }

    Config cfg;
    try {
        if (root["config_version"]) cfg.config_version = root["config_version"].as<uint32_t>();

        if (!root["max_connections_global"]) {
            throw ConfigError(ConfigError::Kind::Yaml, "missing field `max_connections_global`");
        }
        cfg.limits.max_connections_global = root["max_connections_global"].as<size_t>();
        if (cfg.limits.max_connections_global == 0) {
            throw ConfigError(ConfigError::Kind::Yaml, "max_connections_global must be > 0");
        }

        if (!root["idle_timeout_ms"]) {
            throw ConfigError(ConfigError::Kind::Yaml, "missing field `idle_timeout_ms`");
        }
        cfg.limits.idle_timeout_ms = root["idle_timeout_ms"].as<uint64_t>();

        if (root["blocked_ips_path"]) {
            cfg.blocked_ips_path = root["blocked_ips_path"].as<std::string>();
        }

        if (root["rate_limit"]) {
            cfg.rate_limit = parse_rate_limit(root["rate_limit"]);
        }

        if (root["blacklist"] && root["blacklist"].IsMap()) {
            auto bl = root["blacklist"];
            if (bl["enabled"]) cfg.blacklist.enabled = bl["enabled"].as<bool>();
            if (bl["ips"] && bl["ips"].IsSequence()) {
                for (const auto& item : bl["ips"]) cfg.blacklist.ips.push_back(item.as<std::string>());
            }
            if (bl["countries"] && bl["countries"].IsSequence()) {
                for (const auto& item : bl["countries"]) cfg.blacklist.countries.push_back(item.as<std::string>());
            }
        }

        if (root["whitelist"] && root["whitelist"].IsMap()) {
            auto wl = root["whitelist"];
            if (wl["enabled"]) cfg.whitelist.enabled = wl["enabled"].as<bool>();
            if (wl["ips"] && wl["ips"].IsSequence()) {
                for (const auto& item : wl["ips"]) cfg.whitelist.ips.push_back(item.as<std::string>());
            }
            if (wl["countries"] && wl["countries"].IsSequence()) {
                for (const auto& item : wl["countries"]) cfg.whitelist.countries.push_back(item.as<std::string>());
            }
        }

        if (root["admin"] && root["admin"].IsMap()) {
            auto adm = root["admin"];
            if (adm["bind"]) cfg.admin.bind = adm["bind"].as<std::string>();
            if (adm["port"]) cfg.admin.port = adm["port"].as<uint16_t>();
            if (adm["api_key"] && !adm["api_key"].IsNull()) {
                cfg.admin.api_key = adm["api_key"].as<std::string>();
            }
        }

        if (root["logging"] && root["logging"].IsMap()) {
            auto lg = root["logging"];
            if (lg["format"]) cfg.logging.format = lg["format"].as<std::string>();
        }

        if (!root["pools"] || !root["pools"].IsMap()) {
            throw ConfigError(ConfigError::Kind::Yaml, "missing field `pools`");
        }
        for (const auto& kv : root["pools"]) {
            std::string pool_name = kv.first.as<std::string>();
            const auto& pn = kv.second;
            Pool pool;
            if (!pn["strategy"]) throw ConfigError(ConfigError::Kind::Yaml, "pool '" + pool_name + "' missing `strategy`");
            pool.strategy = parse_strategy(pn["strategy"].as<std::string>());

            if (!pn["backends"] || !pn["backends"].IsSequence()) {
                throw ConfigError(ConfigError::Kind::Yaml, "pool '" + pool_name + "' missing `backends` list");
            }
            for (const auto& bn : pn["backends"]) {
                std::string s = bn.as<std::string>();
                auto parsed = SocketAddr::parse(s);
                if (!parsed) {
                    throw ConfigError(ConfigError::Kind::Yaml, "invalid socket address '" + s + "'");
                }
                pool.backends.push_back(*parsed);
            }

            if (!pn["interval_ms"]) throw ConfigError(ConfigError::Kind::Yaml, "pool '" + pool_name + "' missing `interval_ms`");
            if (!pn["failure_threshold"]) throw ConfigError(ConfigError::Kind::Yaml, "pool '" + pool_name + "' missing `failure_threshold`");
            if (!pn["recovery_threshold"]) throw ConfigError(ConfigError::Kind::Yaml, "pool '" + pool_name + "' missing `recovery_threshold`");
            if (!pn["dial_timeout_ms"]) throw ConfigError(ConfigError::Kind::Yaml, "pool '" + pool_name + "' missing `dial_timeout_ms`");

            pool.health_check.interval_ms = pn["interval_ms"].as<uint64_t>();
            pool.health_check.failure_threshold = pn["failure_threshold"].as<size_t>();
            pool.health_check.recovery_threshold = pn["recovery_threshold"].as<size_t>();
            pool.health_check.dial_timeout_ms = pn["dial_timeout_ms"].as<uint64_t>();
            if (pool.health_check.failure_threshold == 0 || pool.health_check.recovery_threshold == 0) {
                throw ConfigError(ConfigError::Kind::Yaml, "health check thresholds must be > 0");
            }
            if (pn["protocol"]) {
                pool.health_check.protocol = parse_protocol(pn["protocol"].as<std::string>());
            }

            cfg.pools.emplace(std::move(pool_name), std::move(pool));
        }

        if (!root["listeners"] || !root["listeners"].IsSequence()) {
            throw ConfigError(ConfigError::Kind::Yaml, "missing field `listeners`");
        }
        for (const auto& ln : root["listeners"]) {
            Listener l;
            if (!ln["name"]) throw ConfigError(ConfigError::Kind::Yaml, "listener missing `name`");
            if (!ln["listen_addr"]) throw ConfigError(ConfigError::Kind::Yaml, "listener missing `listen_addr`");
            if (!ln["pool"]) throw ConfigError(ConfigError::Kind::Yaml, "listener missing `pool`");

            l.name = ln["name"].as<std::string>();
            std::string addr_str = ln["listen_addr"].as<std::string>();
            auto parsed_addr = SocketAddr::parse(addr_str);
            if (!parsed_addr) {
                throw ConfigError(ConfigError::Kind::Yaml, "invalid listen_addr '" + addr_str + "'");
            }
            l.listen_addr = *parsed_addr;
            l.pool = ln["pool"].as<std::string>();

            if (ln["sni_rules"] && ln["sni_rules"].IsMap()) {
                std::unordered_map<std::string, std::string> rules;
                for (const auto& rk : ln["sni_rules"]) {
                    rules[rk.first.as<std::string>()] = rk.second.as<std::string>();
                }
                l.sni_rules = std::move(rules);
            }
            if (ln["max_connections"] && !ln["max_connections"].IsNull()) {
                size_t mc = ln["max_connections"].as<size_t>();
                if (mc == 0) throw ConfigError(ConfigError::Kind::Yaml, "listener max_connections must be > 0");
                l.max_connections = mc;
            }
            if (ln["protocol"]) {
                l.protocol = parse_protocol(ln["protocol"].as<std::string>());
            }
            if (ln["rate_limit"] && !ln["rate_limit"].IsNull()) {
                l.rate_limit = parse_rate_limit(ln["rate_limit"]);
            }
            cfg.listeners.push_back(std::move(l));
        }
    } catch (const ConfigError&) {
        throw;
    } catch (const YAML::Exception& e) {
        throw ConfigError(ConfigError::Kind::Yaml, std::string("failed to parse YAML: ") + e.what());
    }

    validate_config(cfg);
    return cfg;
}

Config load_from_file(const std::filesystem::path& path) {
    std::ifstream ifs(path);
    if (!ifs.is_open()) {
        throw ConfigError(ConfigError::Kind::Io, "failed to read config file: " + path.string());
    }
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return parse_yaml(oss.str());
}

void validate_config(const Config& cfg) {
    if (cfg.listeners.empty()) {
        throw ConfigError(ConfigError::Kind::Validation, "validation error: at least one listener is required");
    }

    for (const auto& l : cfg.listeners) {
        if (l.name.empty()) {
            throw ConfigError(ConfigError::Kind::Validation, "validation error: listener name must not be empty");
        }
        if (cfg.pools.find(l.pool) == cfg.pools.end()) {
            throw ConfigError(ConfigError::Kind::Validation,
                "validation error: listener '" + l.name + "' references unknown pool '" + l.pool + "'");
        }
    }

    std::set<SocketAddr> seen_tcp;
    std::set<SocketAddr> seen_udp;
    for (const auto& l : cfg.listeners) {
        if (l.protocol == Protocol::Tcp) {
            if (!seen_tcp.insert(l.listen_addr).second) {
                throw ConfigError(ConfigError::Kind::Validation,
                    "validation error: duplicate TCP listen address: " + l.listen_addr.to_string());
            }
        } else if (l.protocol == Protocol::Udp) {
            if (!seen_udp.insert(l.listen_addr).second) {
                throw ConfigError(ConfigError::Kind::Validation,
                    "validation error: duplicate UDP listen address: " + l.listen_addr.to_string());
            }
        } else {
            bool ok_tcp = seen_tcp.insert(l.listen_addr).second;
            bool ok_udp = seen_udp.insert(l.listen_addr).second;
            if (!ok_tcp || !ok_udp) {
                throw ConfigError(ConfigError::Kind::Validation,
                    "validation error: duplicate listen address (TCP or UDP already bound): " + l.listen_addr.to_string());
            }
        }
    }

    if (cfg.blacklist.enabled) {
        for (const auto& ip_str : cfg.blacklist.ips) {
            std::string err;
            if (!IpNetworkRange::parse(ip_str, &err)) {
                throw ConfigError(ConfigError::Kind::Validation,
                    "validation error: invalid blacklist entry '" + ip_str + "': " + err);
            }
        }
    }

    if (cfg.whitelist.enabled) {
        for (const auto& ip_str : cfg.whitelist.ips) {
            std::string err;
            if (!IpNetworkRange::parse(ip_str, &err)) {
                throw ConfigError(ConfigError::Kind::Validation,
                    "validation error: invalid whitelist entry '" + ip_str + "': " + err);
            }
        }
    }
}

std::string to_yaml(const Config& cfg) {
    YAML::Emitter out;
    out << YAML::BeginMap;
    out << YAML::Key << "config_version" << YAML::Value << cfg.config_version;
    out << YAML::Key << "max_connections_global" << YAML::Value << cfg.limits.max_connections_global;
    out << YAML::Key << "idle_timeout_ms" << YAML::Value << cfg.limits.idle_timeout_ms;
    out << YAML::Key << "blocked_ips_path" << YAML::Value << cfg.blocked_ips_path;

    out << YAML::Key << "rate_limit" << YAML::Value << YAML::BeginMap;
    out << YAML::Key << "enabled" << YAML::Value << cfg.rate_limit.enabled;
    out << YAML::Key << "max_conns_per_ip" << YAML::Value << cfg.rate_limit.max_conns_per_ip;
    out << YAML::Key << "window_ms" << YAML::Value << cfg.rate_limit.window_ms;
    out << YAML::EndMap;

    out << YAML::Key << "blacklist" << YAML::Value << YAML::BeginMap;
    out << YAML::Key << "enabled" << YAML::Value << cfg.blacklist.enabled;
    out << YAML::Key << "ips" << YAML::Value << cfg.blacklist.ips;
    out << YAML::Key << "countries" << YAML::Value << cfg.blacklist.countries;
    out << YAML::EndMap;

    out << YAML::Key << "whitelist" << YAML::Value << YAML::BeginMap;
    out << YAML::Key << "enabled" << YAML::Value << cfg.whitelist.enabled;
    out << YAML::Key << "ips" << YAML::Value << cfg.whitelist.ips;
    out << YAML::Key << "countries" << YAML::Value << cfg.whitelist.countries;
    out << YAML::EndMap;

    out << YAML::Key << "admin" << YAML::Value << YAML::BeginMap;
    out << YAML::Key << "bind" << YAML::Value << cfg.admin.bind;
    out << YAML::Key << "port" << YAML::Value << cfg.admin.port;
    out << YAML::EndMap;

    out << YAML::Key << "logging" << YAML::Value << YAML::BeginMap;
    out << YAML::Key << "format" << YAML::Value << cfg.logging.format;
    out << YAML::EndMap;

    out << YAML::Key << "listeners" << YAML::Value << YAML::BeginSeq;
    for (const auto& l : cfg.listeners) {
        out << YAML::BeginMap;
        out << YAML::Key << "name" << YAML::Value << l.name;
        out << YAML::Key << "listen_addr" << YAML::Value << l.listen_addr.to_string();
        out << YAML::Key << "pool" << YAML::Value << l.pool;
        out << YAML::Key << "protocol" << YAML::Value << to_string(l.protocol);
        if (l.max_connections) {
            out << YAML::Key << "max_connections" << YAML::Value << *l.max_connections;
        }
        if (l.sni_rules) {
            out << YAML::Key << "sni_rules" << YAML::Value << YAML::BeginMap;
            for (const auto& [k, v] : *l.sni_rules) {
                out << YAML::Key << k << YAML::Value << v;
            }
            out << YAML::EndMap;
        }
        out << YAML::EndMap;
    }
    out << YAML::EndSeq;

    out << YAML::Key << "pools" << YAML::Value << YAML::BeginMap;
    for (const auto& [name, p] : cfg.pools) {
        out << YAML::Key << name << YAML::Value << YAML::BeginMap;
        out << YAML::Key << "strategy" << YAML::Value << to_string(p.strategy);
        std::vector<std::string> bstrs;
        bstrs.reserve(p.backends.size());
        for (const auto& b : p.backends) bstrs.push_back(b.to_string());
        out << YAML::Key << "backends" << YAML::Value << bstrs;
        out << YAML::Key << "interval_ms" << YAML::Value << p.health_check.interval_ms;
        out << YAML::Key << "failure_threshold" << YAML::Value << p.health_check.failure_threshold;
        out << YAML::Key << "recovery_threshold" << YAML::Value << p.health_check.recovery_threshold;
        out << YAML::Key << "dial_timeout_ms" << YAML::Value << p.health_check.dial_timeout_ms;
        out << YAML::Key << "protocol" << YAML::Value << to_string(p.health_check.protocol);
        out << YAML::EndMap;
    }
    out << YAML::EndMap;

    out << YAML::EndMap;
    return std::string(out.c_str()) + "\n";
}

std::optional<std::string> GatewayRouter::resolve(
    uint16_t local_port,
    const std::optional<std::string>& sni_hostname) const {
    auto sni_it = sni_routes.find(local_port);
    if (sni_it != sni_routes.end()) {
        if (auto svc = sni_it->second.resolve(local_port, sni_hostname)) {
            return svc;
        }
    }
    auto port_it = port_routes.find(local_port);
    if (port_it != port_routes.end()) {
        return port_it->second;
    }
    return std::nullopt;
}

std::shared_ptr<ValidatedConfig> ValidatedConfig::create(Config raw_cfg) {
    auto vc = std::make_shared<ValidatedConfig>();
    auto router = std::make_shared<GatewayRouter>();

    for (const auto& l : raw_cfg.listeners) {
        uint16_t port = l.listen_addr.port;
        router->port_routes[port] = l.pool;
        if (l.sni_rules.has_value()) {
            router->sni_routes.emplace(port, router::SniRouter(*l.sni_rules));
        }
    }
    vc->router = std::move(router);

    for (const auto& [pool_name, pool] : raw_cfg.pools) {
        std::shared_ptr<loadbalancer::LoadBalancer> lb;
        switch (pool.strategy) {
            case Strategy::RoundRobin:
                lb = std::make_shared<loadbalancer::RoundRobin>();
                break;
            case Strategy::LeastConnections:
                lb = std::make_shared<loadbalancer::LeastConnections>();
                break;
            case Strategy::Random:
                lb = std::make_shared<loadbalancer::Random>();
                break;
            case Strategy::IpHash:
                lb = std::make_shared<loadbalancer::IpHash>();
                break;
            case Strategy::RandomLeastConnections:
                lb = std::make_shared<loadbalancer::RandomLeastConnections>();
                break;
        }
        vc->load_balancers.emplace(pool_name, std::move(lb));
    }

    if (raw_cfg.blacklist.enabled) {
        for (const auto& ip_str : raw_cfg.blacklist.ips) {
            if (auto r = IpNetworkRange::parse(ip_str)) vc->blacklist_ranges.push_back(*r);
        }
        for (const auto& country : raw_cfg.blacklist.countries) {
            auto cr = geoip::resolve_country_subnets(country);
            vc->blacklist_ranges.insert(vc->blacklist_ranges.end(), cr.begin(), cr.end());
        }
    }

    if (raw_cfg.whitelist.enabled) {
        for (const auto& ip_str : raw_cfg.whitelist.ips) {
            if (auto r = IpNetworkRange::parse(ip_str)) vc->whitelist_ranges.push_back(*r);
        }
        for (const auto& country : raw_cfg.whitelist.countries) {
            auto cr = geoip::resolve_country_subnets(country);
            vc->whitelist_ranges.insert(vc->whitelist_ranges.end(), cr.begin(), cr.end());
        }
    }

    vc->raw = std::move(raw_cfg);
    return vc;
}

} // namespace l4route::config
