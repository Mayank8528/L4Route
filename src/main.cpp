#include "admin/server.hpp"
#include "common/logger.hpp"
#include "config/config.hpp"
#include "config/watcher.hpp"
#include "health/checker.hpp"
#include "health/registry.hpp"
#include "metrics/metrics.hpp"
#include "metrics/server.hpp"
#include "proxy/auto_blocker.hpp"
#include "proxy/listener.hpp"
#include "proxy/rate_limiter.hpp"
#include "proxy/semaphore.hpp"
#include "proxy/udp.hpp"

#include <asio/executor_work_guard.hpp>
#include <asio/io_context.hpp>
#include <asio/signal_set.hpp>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

namespace {

struct Args {
    std::optional<std::string> config_path;
    bool check = false;
};

Args parse_args(int argc, char** argv) {
    Args args;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--check" || a == "-c") {
            args.check = true;
        } else if (a == "--config" || a == "-C") {
            if (i + 1 < argc) {
                args.config_path = argv[++i];
            }
        } else if (a.rfind("--config=", 0) == 0) {
            args.config_path = a.substr(9);
        } else if (a == "--help" || a == "-h") {
            std::cerr << "Usage: traffic-gateway [OPTIONS]\n"
                      << "  --config <PATH>   Path to gateway YAML config file\n"
                      << "  -C <PATH>         Short alias for --config\n"
                      << "  --check, -c       Validate config and exit\n"
                      << "  --help, -h        Show this help message\n";
            std::exit(0);
        } else {
            std::cerr << "WARNING: unknown argument '" << a << "' (ignored). Use --help for usage.\n";
        }
    }
    return args;
}

std::filesystem::path get_default_config_path() {
    std::error_code ec;
    if (std::filesystem::exists("gateway.yaml", ec)) {
        return std::filesystem::path("gateway.yaml");
    }
    if (std::filesystem::exists("config/gateway.yaml", ec)) {
        return std::filesystem::path("config/gateway.yaml");
    }
    auto src_cfg = std::filesystem::path(L4ROUTE_SOURCE_DIR) / "config/gateway.yaml";
    if (std::filesystem::exists(src_cfg, ec)) {
        return src_cfg;
    }
    return std::filesystem::path("config/gateway.yaml");
}

std::filesystem::path resolve_config_path(const std::optional<std::string>& arg_path) {
    std::filesystem::path raw;
    if (arg_path.has_value()) {
        raw = *arg_path;
    } else if (const char* env_p = std::getenv("GATEWAY_CONFIG")) {
        std::string s(env_p);
        if (!s.empty()) raw = s;
        else raw = get_default_config_path();
    } else {
        raw = get_default_config_path();
    }
    std::error_code ec;
    auto canon = std::filesystem::canonical(raw, ec);
    return ec ? raw : canon;
}

void check_os_limits(size_t global_limit) {
    const size_t ceiling = 16384;
    if (global_limit > ceiling) {
        l4route::log::warn(
            "Configured max_connections_global (" + std::to_string(global_limit) +
            ") exceeds safe OS socket handle ceiling (" + std::to_string(ceiling) + ")",
            {{"limit", std::to_string(global_limit)}, {"ceiling", std::to_string(ceiling)}});
    }
}

struct ActiveHealthEntry {
    std::shared_ptr<l4route::health::HealthChecker> checker;
    l4route::config::HealthCheckConfig cfg;
    std::vector<l4route::BackendAddr> backends;
};

struct ActiveListenerEntry {
    l4route::config::Listener cfg;
    std::shared_ptr<l4route::proxy::TcpListenerTask> tcp_task;
    std::shared_ptr<l4route::proxy::UdpListenerTask> udp_task;
};

using ListenerKey = std::pair<uint16_t, l4route::config::Protocol>;

std::atomic<bool> g_shutdown_requested{false};

#ifdef _WIN32
BOOL WINAPI console_ctrl_handler(DWORD ctrl_type) {
    if (ctrl_type == CTRL_C_EVENT || ctrl_type == CTRL_BREAK_EVENT || ctrl_type == CTRL_CLOSE_EVENT) {
        g_shutdown_requested.store(true, std::memory_order_release);
        return TRUE;
    }
    return FALSE;
}
#endif

} // namespace

int main(int argc, char** argv) {
    Args args = parse_args(argc, argv);
    std::filesystem::path config_path = resolve_config_path(args.config_path);

    if (args.check) {
        try {
            (void)l4route::config::load_from_file(config_path);
            std::cout << "Configuration check: OK (config file '" << config_path.string() << "' is valid)\n";
            return 0;
        } catch (const std::exception& e) {
            std::cerr << "Configuration check: FAILED\n";
            std::cerr << "Error: " << e.what() << "\n";
            return 1;
        }
    }

    l4route::config::Config cfg;
    try {
        cfg = l4route::config::load_from_file(config_path);
    } catch (const std::exception& e) {
        std::cerr << "FATAL: failed to load config from " << config_path.string() << ": " << e.what() << "\n";
        return 1;
    }

    std::string log_format = cfg.logging.format;
    if (const char* env_fmt = std::getenv("LOG_FORMAT")) {
        log_format = env_fmt;
    }
    l4route::log::init(log_format);
    l4route::log::info("config loaded successfully", {{"path", config_path.string()}});

    check_os_limits(cfg.limits.max_connections_global);

    l4route::metrics::init();

    // Shared IO context & worker pool
    asio::io_context io;
    auto work_guard = asio::make_work_guard(io);

    const unsigned int hw = std::thread::hardware_concurrency();
    const unsigned int worker_count = std::max(4u, hw == 0 ? 4u : hw);
    std::vector<std::thread> io_threads;
    io_threads.reserve(worker_count);
    for (unsigned int i = 0; i < worker_count; ++i) {
        io_threads.emplace_back([&io]() { io.run(); });
    }

    auto health_mutex = std::make_shared<std::mutex>();
    auto health_map = std::make_shared<l4route::proxy::HealthMap>();
    auto health_checkers_mutex = std::make_shared<std::mutex>();
    std::unordered_map<std::string, ActiveHealthEntry> active_checkers;

    {
        std::lock_guard<std::mutex> hlock(*health_mutex);
        std::lock_guard<std::mutex> clock(*health_checkers_mutex);
        for (const auto& [pool_name, pool] : cfg.pools) {
            auto reg = std::make_shared<l4route::health::HealthRegistry>(pool.health_check);
            reg->register_all(pool.backends);
            (*health_map)[pool_name] = reg;

            auto checker = std::make_shared<l4route::health::HealthChecker>(
                io, pool.backends, reg, pool.health_check);
            checker->start();
            active_checkers[pool_name] = ActiveHealthEntry{checker, pool.health_check, pool.backends};
        }
    }

    auto global_registry = std::make_shared<l4route::health::BackendRegistry>();
    auto global_semaphore = std::make_shared<l4route::proxy::AsyncSemaphore>(cfg.limits.max_connections_global);
    auto rate_limiter = std::make_shared<l4route::proxy::RateLimiter>(cfg.rate_limit);
    auto auto_blocker = std::make_shared<l4route::proxy::AutoBlocker>(cfg.blocked_ips_path);

    auto initial_validated = l4route::config::ValidatedConfig::create(cfg);
    auto config_store = std::make_shared<l4route::config::ConfigStore>(std::move(initial_validated));

    l4route::admin::set_shared_state(config_store, health_mutex, health_map, auto_blocker);

    l4route::metrics::AdminMetricsServer admin_server(cfg.admin, config_store, health_mutex, health_map);
    admin_server.start();

    auto listeners_mutex = std::make_shared<std::mutex>();
    std::map<ListenerKey, ActiveListenerEntry> spawned_listeners;

    auto spawn_one_listener = [&](const l4route::config::Listener& l_cfg,
                                  l4route::config::Protocol proto,
                                  std::string& err_out) -> std::optional<ActiveListenerEntry> {
        std::shared_ptr<l4route::proxy::AsyncSemaphore> l_sem;
        if (l_cfg.max_connections.has_value()) {
            l_sem = std::make_shared<l4route::proxy::AsyncSemaphore>(*l_cfg.max_connections);
        }
        auto eff_rl = l_cfg.rate_limit.has_value()
            ? std::make_shared<l4route::proxy::RateLimiter>(*l_cfg.rate_limit)
            : rate_limiter;

        ActiveListenerEntry entry;
        entry.cfg = l_cfg;

        if (proto == l4route::config::Protocol::Udp) {
            auto task = std::make_shared<l4route::proxy::UdpListenerTask>(
                io, l_cfg, config_store, global_registry,
                health_mutex, health_map, global_semaphore, l_sem, eff_rl, auto_blocker);
            if (!task->bind(err_out)) return std::nullopt;
            task->start();
            entry.udp_task = std::move(task);
        } else {
            auto task = std::make_shared<l4route::proxy::TcpListenerTask>(
                io, l_cfg, config_store, global_registry,
                health_mutex, health_map, global_semaphore, l_sem, eff_rl, auto_blocker);
            if (!task->bind(err_out)) return std::nullopt;
            task->start();
            entry.tcp_task = std::move(task);
        }
        return entry;
    };

    // Spawn initial listeners
    {
        std::lock_guard<std::mutex> lk(*listeners_mutex);
        for (const auto& l : cfg.listeners) {
            std::vector<l4route::config::Protocol> protos;
            if (l.protocol == l4route::config::Protocol::Tcp) protos = {l4route::config::Protocol::Tcp};
            else if (l.protocol == l4route::config::Protocol::Udp) protos = {l4route::config::Protocol::Udp};
            else protos = {l4route::config::Protocol::Tcp, l4route::config::Protocol::Udp};

            for (auto p : protos) {
                std::string err;
                auto entry = spawn_one_listener(l, p, err);
                if (!entry) {
                    l4route::log::error("listener setup failed", {
                        {"listener", l.name},
                        {"addr", l.listen_addr.to_string()},
                        {"error", err}
                    });
                    return 1;
                }
                spawned_listeners[{l.listen_addr.port, p}] = std::move(*entry);
            }
        }
    }

    // Start hot-reload watcher
    l4route::config::ConfigWatcher watcher(config_path, config_store,
        [&](const std::shared_ptr<const l4route::config::ValidatedConfig>& new_cfg) {
            l4route::log::info("Active configuration dynamically updated in memory.");

            // 1. Synchronize health checkers
            {
                std::lock_guard<std::mutex> clock(*health_checkers_mutex);
                for (const auto& [pool_name, pool] : new_cfg->raw.pools) {
                    bool needs_spawn = false;
                    auto it = active_checkers.find(pool_name);
                    if (it != active_checkers.end()) {
                        const auto& old = it->second;
                        if (old.backends != pool.backends ||
                            old.cfg.interval_ms != pool.health_check.interval_ms ||
                            old.cfg.failure_threshold != pool.health_check.failure_threshold ||
                            old.cfg.recovery_threshold != pool.health_check.recovery_threshold ||
                            old.cfg.dial_timeout_ms != pool.health_check.dial_timeout_ms) {
                            old.checker->stop();
                            active_checkers.erase(it);
                            needs_spawn = true;
                        }
                    } else {
                        needs_spawn = true;
                    }

                    if (needs_spawn) {
                        std::shared_ptr<l4route::health::HealthRegistry> reg;
                        {
                            std::lock_guard<std::mutex> hlock(*health_mutex);
                            auto hit = health_map->find(pool_name);
                            if (hit != health_map->end()) {
                                reg = std::make_shared<l4route::health::HealthRegistry>(
                                    hit->second->states(), hit->second->mutex(), pool.health_check);
                            } else {
                                reg = std::make_shared<l4route::health::HealthRegistry>(pool.health_check);
                            }
                            reg->register_all(pool.backends);
                            (*health_map)[pool_name] = reg;
                        }
                        auto checker = std::make_shared<l4route::health::HealthChecker>(
                            io, pool.backends, reg, pool.health_check);
                        checker->start();
                        active_checkers[pool_name] = ActiveHealthEntry{checker, pool.health_check, pool.backends};
                    }
                }

                std::vector<std::string> removed;
                for (const auto& [pname, _] : active_checkers) {
                    if (new_cfg->raw.pools.find(pname) == new_cfg->raw.pools.end()) {
                        removed.push_back(pname);
                    }
                }
                for (const auto& pname : removed) {
                    active_checkers[pname].checker->stop();
                    active_checkers.erase(pname);
                    std::lock_guard<std::mutex> hlock(*health_mutex);
                    health_map->erase(pname);
                }
            }

            // 2. Update global rate limiter
            rate_limiter->update_config(new_cfg->raw.rate_limit);

            // 3. Synchronize listeners
            {
                std::lock_guard<std::mutex> lk(*listeners_mutex);
                std::vector<ListenerKey> keys_to_stop;
                for (const auto& [key, entry] : spawned_listeners) {
                    uint16_t port = key.first;
                    auto proto = key.second;
                    const l4route::config::Listener* matched = nullptr;
                    for (const auto& nl : new_cfg->raw.listeners) {
                        if (nl.listen_addr.port == port) {
                            bool proto_ok = (nl.protocol == l4route::config::Protocol::Both) || (nl.protocol == proto);
                            if (proto_ok) {
                                matched = &nl;
                                break;
                            }
                        }
                    }
                    if (!matched) {
                        keys_to_stop.push_back(key);
                    } else if (matched->name != entry.cfg.name ||
                               matched->pool != entry.cfg.pool ||
                               matched->max_connections != entry.cfg.max_connections) {
                        keys_to_stop.push_back(key);
                    }
                }

                for (const auto& k : keys_to_stop) {
                    auto it = spawned_listeners.find(k);
                    if (it != spawned_listeners.end()) {
                        if (it->second.tcp_task) it->second.tcp_task->stop();
                        if (it->second.udp_task) it->second.udp_task->stop();
                        spawned_listeners.erase(it);
                    }
                }

                for (const auto& l : new_cfg->raw.listeners) {
                    std::vector<l4route::config::Protocol> protos;
                    if (l.protocol == l4route::config::Protocol::Tcp) protos = {l4route::config::Protocol::Tcp};
                    else if (l.protocol == l4route::config::Protocol::Udp) protos = {l4route::config::Protocol::Udp};
                    else protos = {l4route::config::Protocol::Tcp, l4route::config::Protocol::Udp};

                    for (auto p : protos) {
                        ListenerKey key{l.listen_addr.port, p};
                        if (spawned_listeners.find(key) == spawned_listeners.end()) {
                            std::string err;
                            if (auto entry = spawn_one_listener(l, p, err)) {
                                spawned_listeners[key] = std::move(*entry);
                            } else {
                                l4route::log::error("Failed to spawn new listener", {
                                    {"listener", l.name},
                                    {"error", err}
                                });
                            }
                        }
                    }
                }
            }
        });

#ifdef _WIN32
    SetConsoleCtrlHandler(console_ctrl_handler, TRUE);
#endif
    asio::signal_set signals(io, SIGINT, SIGTERM);
    signals.async_wait([](const asio::error_code& ec, int) {
        if (!ec) {
            g_shutdown_requested.store(true, std::memory_order_release);
        }
    });

    l4route::log::info("traffic gateway running — press Ctrl-C to stop", {
        {"listener_count", std::to_string(cfg.listeners.size())},
        {"pool_count", std::to_string(cfg.pools.size())}
    });

    while (!g_shutdown_requested.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    l4route::log::warn("shutdown signal received");
    watcher.stop();

    // Stop listeners
    {
        std::lock_guard<std::mutex> lk(*listeners_mutex);
        for (auto& [_, entry] : spawned_listeners) {
            if (entry.tcp_task) entry.tcp_task->stop();
            if (entry.udp_task) entry.udp_task->stop();
        }
        spawned_listeners.clear();
    }

    // Stop health checkers
    {
        std::lock_guard<std::mutex> clock(*health_checkers_mutex);
        for (auto& [_, entry] : active_checkers) {
            entry.checker->stop();
        }
        active_checkers.clear();
    }

    // Drain active connections (up to 15s)
    const size_t max_conns = cfg.limits.max_connections_global;
    const auto drain_start = std::chrono::steady_clock::now();
    const auto drain_timeout = std::chrono::seconds(15);

    l4route::log::info("Waiting for active connections to drain gracefully...");
    while (true) {
        size_t avail = global_semaphore->available_permits();
        size_t active = (max_conns > avail) ? (max_conns - avail) : 0;
        if (active == 0) {
            l4route::log::info("All active connections drained cleanly.");
            break;
        }
        if (std::chrono::steady_clock::now() - drain_start >= drain_timeout) {
            l4route::log::warn("Graceful shutdown timed out, forcing termination of remaining connections", {
                {"active_connections", std::to_string(active)}
            });
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    admin_server.stop();
    work_guard.reset();
    io.stop();
    for (auto& t : io_threads) {
        if (t.joinable()) t.join();
    }

    l4route::log::info("shutdown complete");
    return 0;
}
