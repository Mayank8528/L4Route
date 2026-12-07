#include "loadbalancer/load_balancer.hpp"

#include <chrono>
#include <limits>
#include <mutex>
#include <random>
#include <thread>

namespace l4route::loadbalancer {

namespace {

std::shared_mutex g_conns_mutex;
std::unordered_map<BackendAddr, std::shared_ptr<std::atomic<size_t>>, SocketAddrHash> g_active_connections;

std::shared_mutex g_services_mutex;
std::unordered_map<BackendAddr, std::string, SocketAddrHash> g_backend_services;

uint64_t fast_random_u64() {
    thread_local std::mt19937_64 rng([] {
        auto seed = static_cast<uint64_t>(
            std::chrono::steady_clock::now().time_since_epoch().count());
        seed ^= std::hash<std::thread::id>{}(std::this_thread::get_id()) + 0x9e3779b97f4a7c15ULL;
        return seed;
    }());
    return rng();
}

} // namespace

std::unordered_map<BackendAddr, size_t, SocketAddrHash> snapshot_active_connections() {
    std::shared_lock<std::shared_mutex> lock(g_conns_mutex);
    std::unordered_map<BackendAddr, size_t, SocketAddrHash> snap;
    snap.reserve(g_active_connections.size());
    for (const auto& [addr, cnt] : g_active_connections) {
        size_t val = cnt->load(std::memory_order_relaxed);
        if (val > 0) {
            snap.emplace(addr, val);
        }
    }
    return snap;
}

void track_backend_service(const BackendAddr& backend, const std::string& service) {
    std::unique_lock<std::shared_mutex> lock(g_services_mutex);
    g_backend_services[backend] = service;
}

std::optional<std::string> get_backend_service(const BackendAddr& backend) {
    std::shared_lock<std::shared_mutex> lock(g_services_mutex);
    auto it = g_backend_services.find(backend);
    if (it != g_backend_services.end()) return it->second;
    return std::nullopt;
}

void LoadBalancer::on_connection_start(const BackendAddr& backend) {
    std::shared_ptr<std::atomic<size_t>> counter;
    {
        std::shared_lock<std::shared_mutex> rlock(g_conns_mutex);
        auto it = g_active_connections.find(backend);
        if (it != g_active_connections.end()) {
            counter = it->second;
        }
    }
    if (!counter) {
        std::unique_lock<std::shared_mutex> wlock(g_conns_mutex);
        auto& slot = g_active_connections[backend];
        if (!slot) {
            slot = std::make_shared<std::atomic<size_t>>(0);
        }
        counter = slot;
    }
    counter->fetch_add(1, std::memory_order_seq_cst);
}

void LoadBalancer::on_connection_end(const BackendAddr& backend) {
    std::shared_ptr<std::atomic<size_t>> counter;
    {
        std::shared_lock<std::shared_mutex> rlock(g_conns_mutex);
        auto it = g_active_connections.find(backend);
        if (it != g_active_connections.end()) {
            counter = it->second;
        }
    }
    if (!counter) return;

    size_t cur = counter->load(std::memory_order_seq_cst);
    while (cur > 0) {
        if (counter->compare_exchange_weak(cur, cur - 1, std::memory_order_seq_cst)) {
            break;
        }
    }
}

size_t LoadBalancer::get_active_connections(const BackendAddr& backend) const {
    std::shared_lock<std::shared_mutex> lock(g_conns_mutex);
    auto it = g_active_connections.find(backend);
    if (it == g_active_connections.end()) return 0;
    return it->second->load(std::memory_order_relaxed);
}

// --- FirstBackend ---

std::optional<BackendAddr> FirstBackend::pick(
    const std::string&,
    const std::vector<BackendAddr>& backends,
    const health::BackendRegistry& registry,
    const std::optional<asio::ip::address>&) {
    for (const auto& b : backends) {
        if (registry.is_healthy(b)) return b;
    }
    return std::nullopt;
}

// --- RoundRobin ---

std::shared_ptr<std::atomic<size_t>> RoundRobin::get_counter(const std::string& service_id) {
    {
        std::shared_lock<std::shared_mutex> rlock(mutex_);
        auto it = counters_.find(service_id);
        if (it != counters_.end()) return it->second;
    }
    std::unique_lock<std::shared_mutex> wlock(mutex_);
    auto& slot = counters_[service_id];
    if (!slot) {
        slot = std::make_shared<std::atomic<size_t>>(0);
    }
    return slot;
}

std::optional<BackendAddr> RoundRobin::pick(
    const std::string& service_id,
    const std::vector<BackendAddr>& backends,
    const health::BackendRegistry& registry,
    const std::optional<asio::ip::address>&) {
    const size_t n = backends.size();
    if (n == 0) return std::nullopt;

    auto counter = get_counter(service_id);
    const size_t start = counter->fetch_add(1, std::memory_order_relaxed) % n;

    for (size_t i = 0; i < n; ++i) {
        const size_t idx = (start + i) % n;
        if (registry.is_healthy(backends[idx])) {
            return backends[idx];
        }
    }
    return std::nullopt;
}

// --- LeastConnections ---

std::optional<BackendAddr> LeastConnections::pick(
    const std::string&,
    const std::vector<BackendAddr>& backends,
    const health::BackendRegistry& registry,
    const std::optional<asio::ip::address>&) {
    size_t min_conns = std::numeric_limits<size_t>::max();
    std::optional<BackendAddr> chosen;

    for (const auto& b : backends) {
        if (registry.is_healthy(b)) {
            const size_t conns = get_active_connections(b);
            if (conns < min_conns) {
                min_conns = conns;
                chosen = b;
            }
        }
    }
    return chosen;
}

// --- IpHash ---

std::optional<BackendAddr> IpHash::pick(
    const std::string&,
    const std::vector<BackendAddr>& backends,
    const health::BackendRegistry& registry,
    const std::optional<asio::ip::address>& client_ip) {
    std::vector<BackendAddr> healthy;
    healthy.reserve(backends.size());
    for (const auto& b : backends) {
        if (registry.is_healthy(b)) healthy.push_back(b);
    }
    if (healthy.empty()) return std::nullopt;

    if (!client_ip.has_value()) {
        return healthy[0];
    }

    const size_t h = IpAddressHash{}(*client_ip);
    return healthy[h % healthy.size()];
}

// --- Random ---

std::optional<BackendAddr> Random::pick(
    const std::string&,
    const std::vector<BackendAddr>& backends,
    const health::BackendRegistry& registry,
    const std::optional<asio::ip::address>&) {
    std::vector<BackendAddr> healthy;
    healthy.reserve(backends.size());
    for (const auto& b : backends) {
        if (registry.is_healthy(b)) healthy.push_back(b);
    }
    if (healthy.empty()) return std::nullopt;

    const size_t idx = static_cast<size_t>(fast_random_u64() % healthy.size());
    return healthy[idx];
}

// --- RandomLeastConnections ---

std::optional<BackendAddr> RandomLeastConnections::pick(
    const std::string&,
    const std::vector<BackendAddr>& backends,
    const health::BackendRegistry& registry,
    const std::optional<asio::ip::address>&) {
    std::vector<BackendAddr> healthy;
    healthy.reserve(backends.size());
    for (const auto& b : backends) {
        if (registry.is_healthy(b)) healthy.push_back(b);
    }
    const size_t n = healthy.size();
    if (n == 0) return std::nullopt;
    if (n == 1) return healthy[0];

    const size_t idx1 = static_cast<size_t>(fast_random_u64() % n);
    size_t idx2 = static_cast<size_t>(fast_random_u64() % n);
    if (idx1 == idx2) {
        idx2 = (idx1 + 1) % n;
    }

    const BackendAddr& b1 = healthy[idx1];
    const BackendAddr& b2 = healthy[idx2];

    if (get_active_connections(b1) <= get_active_connections(b2)) {
        return b1;
    }
    return b2;
}

} // namespace l4route::loadbalancer
