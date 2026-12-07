#include "metrics/metrics.hpp"

#include <array>
#include <atomic>
#include <mutex>
#include <sstream>
#include <unordered_map>

namespace l4route::metrics {

namespace {

struct HistogramState {
    static constexpr std::array<double, 11> kBuckets = {
        0.0005, 0.001, 0.005, 0.01, 0.025, 0.05, 0.1, 0.25, 0.5, 1.0, 5.0
    };
    std::array<std::atomic<uint64_t>, 12> bucket_counts{}; // +Inf at index 11
    std::atomic<uint64_t> count{0};
    std::mutex sum_mutex;
    double sum{0.0};

    void observe(double val) {
        count.fetch_add(1, std::memory_order_relaxed);
        for (size_t i = 0; i < kBuckets.size(); ++i) {
            if (val <= kBuckets[i]) {
                bucket_counts[i].fetch_add(1, std::memory_order_relaxed);
            }
        }
        bucket_counts[kBuckets.size()].fetch_add(1, std::memory_order_relaxed);
        std::lock_guard<std::mutex> lk(sum_mutex);
        sum += val;
    }

    void render(std::ostringstream& oss, const char* name, const char* help) {
        oss << "# HELP " << name << " " << help << "\n";
        oss << "# TYPE " << name << " histogram\n";
        for (size_t i = 0; i < kBuckets.size(); ++i) {
            oss << name << "_bucket{le=\"" << kBuckets[i] << "\"} "
                << bucket_counts[i].load(std::memory_order_relaxed) << "\n";
        }
        oss << name << "_bucket{le=\"+Inf\"} "
            << bucket_counts[kBuckets.size()].load(std::memory_order_relaxed) << "\n";
        double s = 0.0;
        {
            std::lock_guard<std::mutex> lk(sum_mutex);
            s = sum;
        }
        oss << name << "_sum " << s << "\n";
        oss << name << "_count " << count.load(std::memory_order_relaxed) << "\n";
    }
};

std::atomic<int64_t> g_active_conns{0};

std::mutex g_maps_mutex;
std::unordered_map<std::string, uint64_t> g_bytes_routed;
std::unordered_map<std::string, uint64_t> g_connect_errors;
std::unordered_map<std::string, uint64_t> g_rejected_conns;
std::unordered_map<std::string, int> g_backend_health;

HistogramState g_conn_duration;
HistogramState g_dial_duration;

} // namespace

void init() {
    g_active_conns.store(0, std::memory_order_relaxed);
}

void inc_active_connections() {
    g_active_conns.fetch_add(1, std::memory_order_relaxed);
}

void dec_active_connections() {
    g_active_conns.fetch_sub(1, std::memory_order_relaxed);
}

void set_active_connections(int64_t n) {
    g_active_conns.store(n, std::memory_order_relaxed);
}

void inc_connect_error() {
    inc_connect_error_with_reason("connection_failed");
}

void inc_connect_error_with_reason(std::string_view reason) {
    std::lock_guard<std::mutex> lk(g_maps_mutex);
    g_connect_errors[std::string(reason)] += 1;
}

void inc_rejected() {
    inc_rejected_with_reason("unknown");
}

void inc_rejected_with_reason(std::string_view reason) {
    std::lock_guard<std::mutex> lk(g_maps_mutex);
    g_rejected_conns[std::string(reason)] += 1;
}

void observe_bytes(std::string_view direction, uint64_t n) {
    std::lock_guard<std::mutex> lk(g_maps_mutex);
    g_bytes_routed[std::string(direction)] += n;
}

void observe_connection_duration(double duration_secs) {
    g_conn_duration.observe(duration_secs);
}

void observe_dial_duration(double duration_secs) {
    g_dial_duration.observe(duration_secs);
}

void set_backend_health(std::string_view addr, bool up) {
    std::lock_guard<std::mutex> lk(g_maps_mutex);
    g_backend_health[std::string(addr)] = up ? 1 : 0;
}

std::string render_prometheus() {
    std::ostringstream oss;

    oss << "# HELP " << ACTIVE_CONNS << " Currently open connections on the gateway\n";
    oss << "# TYPE " << ACTIVE_CONNS << " gauge\n";
    oss << ACTIVE_CONNS << " " << g_active_conns.load(std::memory_order_relaxed) << "\n";

    std::unordered_map<std::string, uint64_t> bytes_copy;
    std::unordered_map<std::string, uint64_t> errors_copy;
    std::unordered_map<std::string, uint64_t> rejected_copy;
    std::unordered_map<std::string, int> health_copy;
    {
        std::lock_guard<std::mutex> lk(g_maps_mutex);
        bytes_copy = g_bytes_routed;
        errors_copy = g_connect_errors;
        rejected_copy = g_rejected_conns;
        health_copy = g_backend_health;
    }

    oss << "# HELP " << BYTES_ROUTED_TOTAL << " Total bytes routed through the gateway\n";
    oss << "# TYPE " << BYTES_ROUTED_TOTAL << " counter\n";
    for (const auto& [dir, val] : bytes_copy) {
        oss << BYTES_ROUTED_TOTAL << "{direction=\"" << dir << "\"} " << val << "\n";
    }

    oss << "# HELP " << CONNECT_ERRORS_TOTAL << " Backend connect failures\n";
    oss << "# TYPE " << CONNECT_ERRORS_TOTAL << " counter\n";
    for (const auto& [reason, val] : errors_copy) {
        oss << CONNECT_ERRORS_TOTAL << "{reason=\"" << reason << "\"} " << val << "\n";
    }

    oss << "# HELP " << REJECTED_CONNECTIONS_TOTAL << " Connections rejected by backpressure\n";
    oss << "# TYPE " << REJECTED_CONNECTIONS_TOTAL << " counter\n";
    for (const auto& [reason, val] : rejected_copy) {
        oss << REJECTED_CONNECTIONS_TOTAL << "{reason=\"" << reason << "\"} " << val << "\n";
    }

    oss << "# HELP " << BACKEND_HEALTH << " Per-backend health: 1=up 0=down (labelled by addr)\n";
    oss << "# TYPE " << BACKEND_HEALTH << " gauge\n";
    for (const auto& [addr, val] : health_copy) {
        oss << BACKEND_HEALTH << "{addr=\"" << addr << "\"} " << val << "\n";
    }

    g_conn_duration.render(oss, CONN_DURATION_SECONDS, "Duration of connections in seconds");
    g_dial_duration.render(oss, DIAL_DURATION_SECONDS, "Backend dial latency in seconds");

    return oss.str();
}

} // namespace l4route::metrics
