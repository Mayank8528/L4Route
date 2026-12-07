#include "admin/server.hpp"
#include "common/logger.hpp"
#include "loadbalancer/load_balancer.hpp"

#include <chrono>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <nlohmann/json.hpp>
#include <sstream>
#include <thread>

namespace l4route::admin {

namespace {

struct ReloadStatus {
    std::string timestamp = "Initial Startup";
    bool success = true;
    std::optional<std::string> error;
};

struct LogEvent {
    uint64_t timestamp = 0;
    std::string severity;
    std::optional<std::string> service;
    std::string message;
};

std::mutex g_state_mutex;
std::shared_ptr<config::ConfigStore> g_config_store;
std::shared_ptr<std::mutex> g_health_mutex;
std::shared_ptr<proxy::HealthMap> g_health_map;
std::shared_ptr<proxy::AutoBlocker> g_auto_blocker;

std::mutex g_reload_mutex;
ReloadStatus g_reload_status;

std::mutex g_events_mutex;
std::deque<LogEvent> g_live_events;

uint64_t unix_now_secs() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());
}

nlohmann::json events_to_json(const std::deque<LogEvent>& evs) {
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& e : evs) {
        nlohmann::json obj;
        obj["timestamp"] = e.timestamp;
        obj["severity"] = e.severity;
        if (e.service.has_value()) obj["service"] = *e.service;
        else obj["service"] = nullptr;
        obj["message"] = e.message;
        arr.push_back(std::move(obj));
    }
    return arr;
}

std::optional<std::string> read_web_asset(const std::string& filename) {
    std::vector<std::filesystem::path> candidates = {
        std::filesystem::path("web") / filename,
        std::filesystem::path(L4ROUTE_SOURCE_DIR) / "web" / filename
    };
    for (const auto& p : candidates) {
        std::error_code ec;
        if (std::filesystem::exists(p, ec)) {
            std::ifstream ifs(p, std::ios::binary);
            if (ifs.is_open()) {
                std::ostringstream oss;
                oss << ifs.rdbuf();
                return oss.str();
            }
        }
    }
    return std::nullopt;
}

bool check_api_key(const httplib::Request& req, httplib::Response& res,
                   const std::optional<std::string>& api_key) {
    if (!api_key.has_value() || api_key->empty()) return true;

    if (req.has_header("Authorization")) {
        const std::string auth = req.get_header_value("Authorization");
        const std::string prefix = "Bearer ";
        if (auth.size() > prefix.size() && auth.compare(0, prefix.size(), prefix) == 0) {
            if (auth.substr(prefix.size()) == *api_key) return true;
        }
    }
    if (req.has_header("X-API-Key")) {
        if (req.get_header_value("X-API-Key") == *api_key) return true;
    }

    res.status = 401;
    res.set_content(
        R"({"error":"unauthorized","message":"Valid API key required via Authorization: Bearer <key> or X-API-Key header"})",
        "application/json");
    return false;
}

} // namespace

void set_shared_state(
    std::shared_ptr<config::ConfigStore> config_store,
    std::shared_ptr<std::mutex> health_mutex,
    std::shared_ptr<proxy::HealthMap> health_map,
    std::shared_ptr<proxy::AutoBlocker> auto_blocker) {
    {
        std::lock_guard<std::mutex> lk(g_state_mutex);
        g_config_store = std::move(config_store);
        g_health_mutex = std::move(health_mutex);
        g_health_map = std::move(health_map);
        g_auto_blocker = std::move(auto_blocker);
    }
    {
        std::lock_guard<std::mutex> lk(g_reload_mutex);
        g_reload_status = ReloadStatus{"Initial Startup", true, std::nullopt};
    }
    {
        std::lock_guard<std::mutex> lk(g_events_mutex);
        g_live_events.clear();
        g_live_events.push_back(LogEvent{
            unix_now_secs(),
            "INFO",
            std::nullopt,
            "L4Route Gateway Admin Engine Initialized"
        });
    }
}

void log_event(const std::string& severity,
               const std::optional<std::string>& service,
               const std::string& message) {
    std::lock_guard<std::mutex> lk(g_events_mutex);
    g_live_events.push_back(LogEvent{unix_now_secs(), severity, service, message});
    while (g_live_events.size() > 500) {
        g_live_events.pop_front();
    }
}

void update_reload_status(bool success, const std::optional<std::string>& error) {
    uint64_t now = unix_now_secs();
    uint64_t secs = now % 86400;
    uint64_t hours = secs / 3600;
    uint64_t mins = (secs % 3600) / 60;
    uint64_t seconds = secs % 60;
    std::ostringstream oss;
    oss << std::setw(2) << std::setfill('0') << hours << ':'
        << std::setw(2) << std::setfill('0') << mins << ':'
        << std::setw(2) << std::setfill('0') << seconds << " UTC";

    std::lock_guard<std::mutex> lk(g_reload_mutex);
    g_reload_status.timestamp = oss.str();
    g_reload_status.success = success;
    g_reload_status.error = error;
}

void register_admin_routes(httplib::Server& server, const std::optional<std::string>& api_key) {
    // Serve Dashboard UI & static assets from web/
    auto serve_index = [api_key](const httplib::Request& req, httplib::Response& res) {
        if (!check_api_key(req, res, api_key)) return;
        if (auto html = read_web_asset("index.html")) {
            res.set_content(*html, "text/html; charset=utf-8");
        } else {
            res.status = 500;
            res.set_content("Admin UI web/index.html not found", "text/plain");
        }
    };
    server.Get("/admin", serve_index);
    server.Get("/admin/", serve_index);

    server.Get("/admin/styles.css", [api_key](const httplib::Request& req, httplib::Response& res) {
        if (!check_api_key(req, res, api_key)) return;
        if (auto css = read_web_asset("styles.css")) {
            res.set_content(*css, "text/css; charset=utf-8");
        } else {
            res.status = 404;
            res.set_content("styles.css not found", "text/plain");
        }
    });

    server.Get("/admin/app.js", [api_key](const httplib::Request& req, httplib::Response& res) {
        if (!check_api_key(req, res, api_key)) return;
        if (auto js = read_web_asset("app.js")) {
            res.set_content(*js, "application/javascript; charset=utf-8");
        } else {
            res.status = 404;
            res.set_content("app.js not found", "text/plain");
        }
    });

    // GET /admin/health
    server.Get("/admin/health", [api_key](const httplib::Request& req, httplib::Response& res) {
        if (!check_api_key(req, res, api_key)) return;

        std::shared_ptr<config::ConfigStore> cfg_store;
        std::shared_ptr<std::mutex> h_mtx;
        std::shared_ptr<proxy::HealthMap> h_map;
        {
            std::lock_guard<std::mutex> lk(g_state_mutex);
            cfg_store = g_config_store;
            h_mtx = g_health_mutex;
            h_map = g_health_map;
        }

        nlohmann::json pools_arr = nlohmann::json::array();
        if (cfg_store && h_mtx && h_map) {
            auto cur = cfg_store->load();
            for (const auto& [pool_name, pool] : cur->raw.pools) {
                size_t total = pool.backends.size();
                size_t healthy = 0;
                std::shared_ptr<health::HealthRegistry> reg;
                {
                    std::lock_guard<std::mutex> lk(*h_mtx);
                    auto it = h_map->find(pool_name);
                    if (it != h_map->end()) reg = it->second;
                }
                if (reg) {
                    for (const auto& addr : pool.backends) {
                        if (reg->is_healthy(addr)) ++healthy;
                    }
                } else {
                    healthy = total;
                }
                pools_arr.push_back({
                    {"service", pool_name},
                    {"healthy_backends", healthy},
                    {"total_backends", total}
                });
            }
        }
        res.set_content(nlohmann::json({{"pools", pools_arr}}).dump(), "application/json");
    });

    // GET /admin/backends
    server.Get("/admin/backends", [api_key](const httplib::Request& req, httplib::Response& res) {
        if (!check_api_key(req, res, api_key)) return;

        std::shared_ptr<config::ConfigStore> cfg_store;
        std::shared_ptr<std::mutex> h_mtx;
        std::shared_ptr<proxy::HealthMap> h_map;
        std::shared_ptr<proxy::AutoBlocker> ab;
        {
            std::lock_guard<std::mutex> lk(g_state_mutex);
            cfg_store = g_config_store;
            h_mtx = g_health_mutex;
            h_map = g_health_map;
            ab = g_auto_blocker;
        }

        if (!cfg_store || !h_mtx || !h_map) {
            res.set_content(nlohmann::json({
                {"pools", nlohmann::json::object()},
                {"listeners", nlohmann::json::array()},
                {"total_active_connections", 0},
                {"max_connections_limit", 0},
                {"blacklist_enabled", false},
                {"blacklist_ips", nlohmann::json::array()},
                {"whitelist_enabled", false},
                {"whitelist_ips", nlohmann::json::array()},
                {"rate_limit_enabled", false},
                {"rate_limit_max_conns", 0},
                {"rate_limit_window_ms", 0},
                {"blocked_ips", nlohmann::json::array()},
                {"reload_status", {{"timestamp", "Initial Startup"}, {"success", true}, {"error", nullptr}}}
            }).dump(), "application/json");
            return;
        }

        auto cur = cfg_store->load();

        nlohmann::json listeners_arr = nlohmann::json::array();
        for (const auto& l : cur->raw.listeners) {
            nlohmann::json sni_val = nullptr;
            if (l.sni_rules.has_value()) {
                sni_val = *l.sni_rules;
            }
            listeners_arr.push_back({
                {"name", l.name},
                {"listen_addr", l.listen_addr.to_string()},
                {"pool", l.pool},
                {"sni_rules", sni_val},
                {"protocol", config::to_string(l.protocol)}
            });
        }

        auto active_snap = loadbalancer::snapshot_active_connections();
        std::unordered_map<std::string, nlohmann::json> draining_by_pool;
        for (const auto& [addr, count] : active_snap) {
            if (count == 0) continue;
            auto svc_opt = loadbalancer::get_backend_service(addr);
            if (!svc_opt) continue;
            bool is_active = false;
            auto pit = cur->raw.pools.find(*svc_opt);
            if (pit != cur->raw.pools.end()) {
                for (const auto& b : pit->second.backends) {
                    if (b == addr) { is_active = true; break; }
                }
            }
            if (!is_active) {
                if (draining_by_pool.find(*svc_opt) == draining_by_pool.end()) {
                    draining_by_pool[*svc_opt] = nlohmann::json::array();
                }
                draining_by_pool[*svc_opt].push_back({
                    {"address", addr.to_string()},
                    {"status", "draining"},
                    {"consecutive_successes", 0},
                    {"consecutive_failures", 0},
                    {"active_connections", count}
                });
            }
        }

        nlohmann::json pools_obj = nlohmann::json::object();
        size_t total_active_connections = 0;

        for (const auto& [pool_name, pool] : cur->raw.pools) {
            std::shared_ptr<health::HealthRegistry> reg;
            {
                std::lock_guard<std::mutex> lk(*h_mtx);
                auto it = h_map->find(pool_name);
                if (it != h_map->end()) reg = it->second;
            }
            std::shared_ptr<loadbalancer::LoadBalancer> lb;
            auto lbit = cur->load_balancers.find(pool_name);
            if (lbit != cur->load_balancers.end()) lb = lbit->second;

            nlohmann::json backends_arr = nlohmann::json::array();
            std::vector<std::pair<BackendAddr, health::BackendEntry>> detailed;
            if (reg) detailed = reg->get_detailed_entries();

            for (const auto& addr : pool.backends) {
                std::string status = "healthy";
                size_t consecutive_successes = 0;
                size_t consecutive_failures = 0;
                if (reg) {
                    if (auto st = reg->get_state(addr)) {
                        if (*st == health::BackendState::Up) status = "healthy";
                        else if (*st == health::BackendState::Down) status = "unhealthy";
                        else status = "half-open";
                    }
                    for (const auto& [da, de] : detailed) {
                        if (da == addr) {
                            consecutive_successes = de.consecutive_successes;
                            consecutive_failures = de.consecutive_failures;
                            break;
                        }
                    }
                }
                size_t active = lb ? lb->get_active_connections(addr) : 0;
                total_active_connections += active;

                backends_arr.push_back({
                    {"address", addr.to_string()},
                    {"status", status},
                    {"consecutive_successes", consecutive_successes},
                    {"consecutive_failures", consecutive_failures},
                    {"active_connections", active}
                });
            }

            auto dit = draining_by_pool.find(pool_name);
            if (dit != draining_by_pool.end()) {
                for (const auto& db : dit->second) {
                    total_active_connections += db["active_connections"].get<size_t>();
                    backends_arr.push_back(db);
                }
                draining_by_pool.erase(dit);
            }

            pools_obj[pool_name] = {
                {"strategy", config::to_debug_name(pool.strategy)},
                {"interval_ms", pool.health_check.interval_ms},
                {"failure_threshold", pool.health_check.failure_threshold},
                {"recovery_threshold", pool.health_check.recovery_threshold},
                {"backends", backends_arr}
            };
        }

        for (const auto& [pool_name, d_arr] : draining_by_pool) {
            for (const auto& db : d_arr) {
                total_active_connections += db["active_connections"].get<size_t>();
            }
            pools_obj[pool_name] = {
                {"strategy", "Draining (Deleted)"},
                {"interval_ms", 0},
                {"failure_threshold", 0},
                {"recovery_threshold", 0},
                {"backends", d_arr}
            };
        }

        nlohmann::json blocked_arr = nlohmann::json::array();
        if (ab) {
            for (const auto& [ip_str, label, rem] : ab->get_blocked_list()) {
                blocked_arr.push_back(nlohmann::json::array({ip_str, label, rem}));
            }
        }

        ReloadStatus rstatus;
        {
            std::lock_guard<std::mutex> lk(g_reload_mutex);
            rstatus = g_reload_status;
        }
        nlohmann::json reload_json = {
            {"timestamp", rstatus.timestamp},
            {"success", rstatus.success},
            {"error", rstatus.error.has_value() ? nlohmann::json(*rstatus.error) : nlohmann::json(nullptr)}
        };

        nlohmann::json resp = {
            {"pools", pools_obj},
            {"listeners", listeners_arr},
            {"total_active_connections", total_active_connections},
            {"max_connections_limit", cur->raw.limits.max_connections_global},
            {"blacklist_enabled", cur->raw.blacklist.enabled},
            {"blacklist_ips", cur->raw.blacklist.ips},
            {"whitelist_enabled", cur->raw.whitelist.enabled},
            {"whitelist_ips", cur->raw.whitelist.ips},
            {"rate_limit_enabled", cur->raw.rate_limit.enabled},
            {"rate_limit_max_conns", cur->raw.rate_limit.max_conns_per_ip},
            {"rate_limit_window_ms", cur->raw.rate_limit.window_ms},
            {"blocked_ips", blocked_arr},
            {"reload_status", reload_json}
        };
        res.set_content(resp.dump(), "application/json");
    });

    // POST /admin/unblock?ip=...
    server.Post("/admin/unblock", [api_key](const httplib::Request& req, httplib::Response& res) {
        if (!check_api_key(req, res, api_key)) return;
        nlohmann::json resp = {{"status", "error"}};
        if (req.has_param("ip")) {
            std::string ip_str = req.get_param_value("ip");
            asio::error_code ec;
            auto ip = asio::ip::make_address(ip_str, ec);
            if (!ec) {
                std::shared_ptr<proxy::AutoBlocker> ab;
                {
                    std::lock_guard<std::mutex> lk(g_state_mutex);
                    ab = g_auto_blocker;
                }
                if (ab && ab->unblock(ip)) {
                    log_event("INFO", std::nullopt, "IP address " + ip.to_string() + " unblocked manually");
                    resp["status"] = "ok";
                }
            }
        }
        res.set_content(resp.dump(), "application/json");
    });

    // POST /admin/promote_block?ip=...
    server.Post("/admin/promote_block", [api_key](const httplib::Request& req, httplib::Response& res) {
        if (!check_api_key(req, res, api_key)) return;
        nlohmann::json resp = {{"status", "error"}};
        if (req.has_param("ip")) {
            std::string ip_str = req.get_param_value("ip");
            asio::error_code ec;
            auto ip = asio::ip::make_address(ip_str, ec);
            if (!ec) {
                std::shared_ptr<proxy::AutoBlocker> ab;
                {
                    std::lock_guard<std::mutex> lk(g_state_mutex);
                    ab = g_auto_blocker;
                }
                if (ab) {
                    ab->promote_to_permanent(ip);
                    log_event("WARN", std::nullopt, "IP address " + ip.to_string() + " promoted to permanent block");
                    resp["status"] = "ok";
                }
            }
        }
        res.set_content(resp.dump(), "application/json");
    });

    // GET /admin/events
    server.Get("/admin/events", [api_key](const httplib::Request& req, httplib::Response& res) {
        if (!check_api_key(req, res, api_key)) return;
        std::deque<LogEvent> copy;
        {
            std::lock_guard<std::mutex> lk(g_events_mutex);
            copy = g_live_events;
        }
        res.set_content(events_to_json(copy).dump(), "application/json");
    });

    // GET /admin/events/stream (SSE)
    server.Get("/admin/events/stream", [api_key](const httplib::Request& req, httplib::Response& res) {
        if (!check_api_key(req, res, api_key)) return;
        res.set_header("Cache-Control", "no-cache");
        res.set_header("Connection", "keep-alive");
        res.set_chunked_content_provider("text/event-stream",
            [](size_t, httplib::DataSink& sink) {
                std::deque<LogEvent> copy;
                {
                    std::lock_guard<std::mutex> lk(g_events_mutex);
                    copy = g_live_events;
                }
                std::string payload = "data: " + events_to_json(copy).dump() + "\n\n";
                if (!sink.write(payload.data(), payload.size())) {
                    return false;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(500));
                return true;
            });
    });

    // GET / POST / DELETE /admin/blacklist
    server.Get("/admin/blacklist", [api_key](const httplib::Request& req, httplib::Response& res) {
        if (!check_api_key(req, res, api_key)) return;
        std::shared_ptr<config::ConfigStore> cfg_store;
        {
            std::lock_guard<std::mutex> lk(g_state_mutex);
            cfg_store = g_config_store;
        }
        if (cfg_store) {
            auto cur = cfg_store->load();
            res.set_content(nlohmann::json(cur->raw.blacklist.ips).dump(), "application/json");
        } else {
            res.set_content("[]", "application/json");
        }
    });

    server.Post("/admin/blacklist", [api_key](const httplib::Request& req, httplib::Response& res) {
        if (!check_api_key(req, res, api_key)) return;
        nlohmann::json resp;
        try {
            auto body = nlohmann::json::parse(req.body);
            std::string ip_str = body.value("ip", "");
            while (!ip_str.empty() && std::isspace(static_cast<unsigned char>(ip_str.front()))) ip_str.erase(ip_str.begin());
            while (!ip_str.empty() && std::isspace(static_cast<unsigned char>(ip_str.back()))) ip_str.pop_back();

            std::string err;
            if (!IpNetworkRange::parse(ip_str, &err)) {
                res.set_content(nlohmann::json({
                    {"status", "error"},
                    {"message", "Invalid CIDR/IP: " + err}
                }).dump(), "application/json");
                return;
            }

            std::shared_ptr<config::ConfigStore> cfg_store;
            {
                std::lock_guard<std::mutex> lk(g_state_mutex);
                cfg_store = g_config_store;
            }
            if (cfg_store) {
                auto cur = cfg_store->load();
                config::Config raw = cur->raw;
                if (std::find(raw.blacklist.ips.begin(), raw.blacklist.ips.end(), ip_str) == raw.blacklist.ips.end()) {
                    raw.blacklist.enabled = true;
                    raw.blacklist.ips.push_back(ip_str);
                    cfg_store->store(config::ValidatedConfig::create(std::move(raw)));
                    log_event("WARN", std::nullopt, "Added IP/CIDR " + ip_str + " to dynamic blacklist");
                }
            }
            resp["status"] = "ok";
        } catch (...) {
            resp["status"] = "error";
        }
        res.set_content(resp.dump(), "application/json");
    });

    server.Delete("/admin/blacklist", [api_key](const httplib::Request& req, httplib::Response& res) {
        if (!check_api_key(req, res, api_key)) return;
        if (!req.has_param("ip")) {
            res.set_content(R"({"status":"error"})", "application/json");
            return;
        }
        std::string ip_str = req.get_param_value("ip");
        std::shared_ptr<config::ConfigStore> cfg_store;
        {
            std::lock_guard<std::mutex> lk(g_state_mutex);
            cfg_store = g_config_store;
        }
        if (cfg_store) {
            auto cur = cfg_store->load();
            config::Config raw = cur->raw;
            raw.blacklist.ips.erase(
                std::remove(raw.blacklist.ips.begin(), raw.blacklist.ips.end(), ip_str),
                raw.blacklist.ips.end());
            cfg_store->store(config::ValidatedConfig::create(std::move(raw)));
            log_event("INFO", std::nullopt, "Removed IP/CIDR " + ip_str + " from dynamic blacklist");
            res.set_content(R"({"status":"ok"})", "application/json");
            return;
        }
        res.set_content(R"({"status":"error"})", "application/json");
    });

    // GET / POST / DELETE /admin/whitelist
    server.Get("/admin/whitelist", [api_key](const httplib::Request& req, httplib::Response& res) {
        if (!check_api_key(req, res, api_key)) return;
        std::shared_ptr<config::ConfigStore> cfg_store;
        {
            std::lock_guard<std::mutex> lk(g_state_mutex);
            cfg_store = g_config_store;
        }
        if (cfg_store) {
            auto cur = cfg_store->load();
            res.set_content(nlohmann::json(cur->raw.whitelist.ips).dump(), "application/json");
        } else {
            res.set_content("[]", "application/json");
        }
    });

    server.Post("/admin/whitelist", [api_key](const httplib::Request& req, httplib::Response& res) {
        if (!check_api_key(req, res, api_key)) return;
        nlohmann::json resp;
        try {
            auto body = nlohmann::json::parse(req.body);
            std::string ip_str = body.value("ip", "");
            while (!ip_str.empty() && std::isspace(static_cast<unsigned char>(ip_str.front()))) ip_str.erase(ip_str.begin());
            while (!ip_str.empty() && std::isspace(static_cast<unsigned char>(ip_str.back()))) ip_str.pop_back();

            std::string err;
            if (!IpNetworkRange::parse(ip_str, &err)) {
                res.set_content(nlohmann::json({
                    {"status", "error"},
                    {"message", "Invalid CIDR/IP: " + err}
                }).dump(), "application/json");
                return;
            }

            std::shared_ptr<config::ConfigStore> cfg_store;
            {
                std::lock_guard<std::mutex> lk(g_state_mutex);
                cfg_store = g_config_store;
            }
            if (cfg_store) {
                auto cur = cfg_store->load();
                config::Config raw = cur->raw;
                if (std::find(raw.whitelist.ips.begin(), raw.whitelist.ips.end(), ip_str) == raw.whitelist.ips.end()) {
                    raw.whitelist.enabled = true;
                    raw.whitelist.ips.push_back(ip_str);
                    cfg_store->store(config::ValidatedConfig::create(std::move(raw)));
                    log_event("INFO", std::nullopt, "Added IP/CIDR " + ip_str + " to dynamic whitelist");
                }
            }
            resp["status"] = "ok";
        } catch (...) {
            resp["status"] = "error";
        }
        res.set_content(resp.dump(), "application/json");
    });

    server.Delete("/admin/whitelist", [api_key](const httplib::Request& req, httplib::Response& res) {
        if (!check_api_key(req, res, api_key)) return;
        if (!req.has_param("ip")) {
            res.set_content(R"({"status":"error"})", "application/json");
            return;
        }
        std::string ip_str = req.get_param_value("ip");
        std::shared_ptr<config::ConfigStore> cfg_store;
        {
            std::lock_guard<std::mutex> lk(g_state_mutex);
            cfg_store = g_config_store;
        }
        if (cfg_store) {
            auto cur = cfg_store->load();
            config::Config raw = cur->raw;
            raw.whitelist.ips.erase(
                std::remove(raw.whitelist.ips.begin(), raw.whitelist.ips.end(), ip_str),
                raw.whitelist.ips.end());
            cfg_store->store(config::ValidatedConfig::create(std::move(raw)));
            log_event("INFO", std::nullopt, "Removed IP/CIDR " + ip_str + " from dynamic whitelist");
            res.set_content(R"({"status":"ok"})", "application/json");
            return;
        }
        res.set_content(R"({"status":"error"})", "application/json");
    });

    // GET /admin/config
    server.Get("/admin/config", [api_key](const httplib::Request& req, httplib::Response& res) {
        if (!check_api_key(req, res, api_key)) return;
        std::shared_ptr<config::ConfigStore> cfg_store;
        {
            std::lock_guard<std::mutex> lk(g_state_mutex);
            cfg_store = g_config_store;
        }
        if (cfg_store) {
            auto cur = cfg_store->load();
            res.set_content(config::to_yaml(cur->raw), "text/plain; charset=utf-8");
        } else {
            res.status = 500;
            res.set_content("Failed to load config", "text/plain");
        }
    });
}

} // namespace l4route::admin
