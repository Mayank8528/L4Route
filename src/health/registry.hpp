#pragma once

#include "common/net_utils.hpp"
#include "config/types.hpp"

#include <memory>
#include <optional>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace l4route::health {

enum class BackendState {
    Up,
    Down,
    HalfOpen
};

inline bool is_up(BackendState s) noexcept {
    return s == BackendState::Up || s == BackendState::HalfOpen;
}

inline std::string to_string(BackendState s) {
    switch (s) {
        case BackendState::Up: return "Up";
        case BackendState::Down: return "Down";
        case BackendState::HalfOpen: return "Half-Open";
    }
    return "Up";
}

struct BackendEntry {
    BackendState state = BackendState::Up;
    size_t consecutive_failures = 0;
    size_t consecutive_successes = 0;
};

struct HealthSnapshot {
    std::vector<BackendState> states;
    bool is_up(size_t idx) const noexcept {
        if (idx >= states.size()) return false;
        return l4route::health::is_up(states[idx]);
    }
};

class HealthRegistry {
public:
    using StateMap = std::unordered_map<BackendAddr, BackendEntry, SocketAddrHash>;

    HealthRegistry() : states_(std::make_shared<StateMap>()), mutex_(std::make_shared<std::shared_mutex>()) {}

    explicit HealthRegistry(config::HealthCheckConfig cfg)
        : states_(std::make_shared<StateMap>()),
          mutex_(std::make_shared<std::shared_mutex>()),
          config_(cfg) {}

    HealthRegistry(std::shared_ptr<StateMap> shared_states,
                   std::shared_ptr<std::shared_mutex> shared_mutex,
                   config::HealthCheckConfig cfg)
        : states_(std::move(shared_states)),
          mutex_(std::move(shared_mutex)),
          config_(cfg) {}

    std::shared_ptr<StateMap> states() const { return states_; }
    std::shared_ptr<std::shared_mutex> mutex() const { return mutex_; }

    void register_backend(const BackendAddr& addr);
    void register_all(const std::vector<BackendAddr>& addrs);

    bool is_healthy(const BackendAddr& addr) const;
    HealthSnapshot snapshot(const std::vector<BackendAddr>& addrs) const;

    void report_success(const BackendAddr& addr);
    void report_failure(const BackendAddr& addr);

    void mark_down(const BackendAddr& addr);
    void mark_up(const BackendAddr& addr);
    void set_state(const BackendAddr& addr, BackendState state);

    std::optional<BackendState> get_state(const BackendAddr& addr) const;
    std::vector<std::pair<BackendAddr, BackendState>> iter_states() const;
    std::vector<std::pair<BackendAddr, BackendEntry>> get_detailed_entries() const;

    size_t size() const;
    bool empty() const;

private:
    std::shared_ptr<StateMap> states_;
    std::shared_ptr<std::shared_mutex> mutex_;
    config::HealthCheckConfig config_;
};

using BackendRegistry = HealthRegistry;

inline std::shared_ptr<HealthRegistry> new_health_registry(const std::vector<BackendAddr>& addrs) {
    auto reg = std::make_shared<HealthRegistry>();
    reg->register_all(addrs);
    return reg;
}

inline std::shared_ptr<HealthRegistry> new_health_registry_with_config(
    const std::vector<BackendAddr>& addrs,
    config::HealthCheckConfig cfg) {
    auto reg = std::make_shared<HealthRegistry>(cfg);
    reg->register_all(addrs);
    return reg;
}

} // namespace l4route::health
