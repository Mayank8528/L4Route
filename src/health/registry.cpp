#include "health/registry.hpp"
#include "admin/events.hpp"
#include "common/logger.hpp"
#include "metrics/metrics.hpp"

#include <mutex>

namespace l4route::health {

void HealthRegistry::register_backend(const BackendAddr& addr) {
    std::unique_lock<std::shared_mutex> lock(*mutex_);
    if (states_->find(addr) == states_->end()) {
        (*states_)[addr] = BackendEntry{BackendState::Up, 0, 0};
        l4route::metrics::set_backend_health(addr.to_string(), true);
    }
}

void HealthRegistry::register_all(const std::vector<BackendAddr>& addrs) {
    std::unique_lock<std::shared_mutex> lock(*mutex_);
    for (const auto& addr : addrs) {
        if (states_->find(addr) == states_->end()) {
            (*states_)[addr] = BackendEntry{BackendState::Up, 0, 0};
            l4route::metrics::set_backend_health(addr.to_string(), true);
        }
    }
}

bool HealthRegistry::is_healthy(const BackendAddr& addr) const {
    std::shared_lock<std::shared_mutex> lock(*mutex_);
    auto it = states_->find(addr);
    if (it == states_->end()) {
        return true; // unknown -> optimistic
    }
    return l4route::health::is_up(it->second.state);
}

HealthSnapshot HealthRegistry::snapshot(const std::vector<BackendAddr>& addrs) const {
    std::shared_lock<std::shared_mutex> lock(*mutex_);
    HealthSnapshot snap;
    snap.states.reserve(addrs.size());
    for (const auto& addr : addrs) {
        auto it = states_->find(addr);
        snap.states.push_back(it != states_->end() ? it->second.state : BackendState::Up);
    }
    return snap;
}

void HealthRegistry::report_success(const BackendAddr& addr) {
    std::optional<std::string> log_msg;
    {
        std::unique_lock<std::shared_mutex> lock(*mutex_);
        auto it = states_->find(addr);
        if (it == states_->end()) return;

        auto& entry = it->second;
        entry.consecutive_failures = 0;
        entry.consecutive_successes += 1;

        if (entry.state == BackendState::Down) {
            entry.state = BackendState::HalfOpen;
            l4route::metrics::set_backend_health(addr.to_string(), true);
            l4route::log::info("backend transitioned to Half-Open (canary probing)", {
                {"backend", addr.to_string()}
            });
            log_msg = "Backend " + addr.to_string() + " transitioned to HALF-OPEN (canary recovery test)";
        } else if (entry.state == BackendState::HalfOpen) {
            if (entry.consecutive_successes >= config_.recovery_threshold) {
                entry.state = BackendState::Up;
                l4route::metrics::set_backend_health(addr.to_string(), true);
                l4route::log::info("backend transitioned to Up (fully recovered)", {
                    {"backend", addr.to_string()},
                    {"successes", std::to_string(entry.consecutive_successes)}
                });
                log_msg = "Backend " + addr.to_string() + " transitioned to UP (fully recovered)";
            }
        }
    }
    if (log_msg) {
        l4route::admin::log_event("INFO", std::nullopt, *log_msg);
    }
}

void HealthRegistry::report_failure(const BackendAddr& addr) {
    std::optional<std::string> log_msg;
    {
        std::unique_lock<std::shared_mutex> lock(*mutex_);
        auto it = states_->find(addr);
        if (it == states_->end()) return;

        auto& entry = it->second;
        entry.consecutive_successes = 0;
        entry.consecutive_failures += 1;

        if (entry.state == BackendState::Up) {
            if (entry.consecutive_failures >= config_.failure_threshold) {
                entry.state = BackendState::Down;
                l4route::metrics::set_backend_health(addr.to_string(), false);
                l4route::log::warn("backend transitioned to Down (circuit opened)", {
                    {"backend", addr.to_string()},
                    {"failures", std::to_string(entry.consecutive_failures)}
                });
                log_msg = "Backend " + addr.to_string() + " transitioned to DOWN (circuit opened)";
            }
        } else if (entry.state == BackendState::HalfOpen) {
            entry.state = BackendState::Down;
            l4route::metrics::set_backend_health(addr.to_string(), false);
            l4route::log::warn("backend in Half-Open failed canary test, returning to Down", {
                {"backend", addr.to_string()}
            });
            log_msg = "Backend " + addr.to_string() + " in HALF-OPEN failed canary test, returning to DOWN";
        }
    }
    if (log_msg) {
        l4route::admin::log_event("ERROR", std::nullopt, *log_msg);
    }
}

void HealthRegistry::mark_down(const BackendAddr& addr) {
    bool changed = false;
    {
        std::unique_lock<std::shared_mutex> lock(*mutex_);
        auto it = states_->find(addr);
        if (it != states_->end() && it->second.state != BackendState::Down) {
            it->second.state = BackendState::Down;
            it->second.consecutive_failures = config_.failure_threshold;
            it->second.consecutive_successes = 0;
            l4route::metrics::set_backend_health(addr.to_string(), false);
            changed = true;
        }
    }
    if (changed) {
        l4route::log::warn("backend marked Down", {{"backend", addr.to_string()}});
        l4route::admin::log_event("WARN", std::nullopt, "Backend " + addr.to_string() + " manually marked DOWN (draining)");
    }
}

void HealthRegistry::mark_up(const BackendAddr& addr) {
    bool changed = false;
    {
        std::unique_lock<std::shared_mutex> lock(*mutex_);
        auto it = states_->find(addr);
        if (it != states_->end() && it->second.state != BackendState::Up) {
            it->second.state = BackendState::Up;
            it->second.consecutive_successes = config_.recovery_threshold;
            it->second.consecutive_failures = 0;
            l4route::metrics::set_backend_health(addr.to_string(), true);
            changed = true;
        }
    }
    if (changed) {
        l4route::log::info("backend marked Up (recovered)", {{"backend", addr.to_string()}});
        l4route::admin::log_event("INFO", std::nullopt, "Backend " + addr.to_string() + " manually marked UP (activated)");
    }
}

void HealthRegistry::set_state(const BackendAddr& addr, BackendState state) {
    std::optional<std::pair<std::string, std::string>> ev;
    {
        std::unique_lock<std::shared_mutex> lock(*mutex_);
        auto it = states_->find(addr);
        if (it == states_->end() || it->second.state == state) return;

        auto& entry = it->second;
        entry.state = state;
        if (state == BackendState::Down) {
            entry.consecutive_failures = config_.failure_threshold;
            entry.consecutive_successes = 0;
            l4route::metrics::set_backend_health(addr.to_string(), false);
            ev = {"ERROR", "Backend " + addr.to_string() + " transitioned to DOWN by active check"};
        } else if (state == BackendState::HalfOpen) {
            entry.consecutive_successes = 0;
            l4route::metrics::set_backend_health(addr.to_string(), true);
            ev = {"INFO", "Backend " + addr.to_string() + " transitioned to HALF-OPEN by active check"};
        } else {
            entry.consecutive_successes = config_.recovery_threshold;
            entry.consecutive_failures = 0;
            l4route::metrics::set_backend_health(addr.to_string(), true);
            ev = {"INFO", "Backend " + addr.to_string() + " transitioned to UP by active check"};
        }
    }
    if (ev) {
        l4route::admin::log_event(ev->first, std::nullopt, ev->second);
    }
}

std::optional<BackendState> HealthRegistry::get_state(const BackendAddr& addr) const {
    std::shared_lock<std::shared_mutex> lock(*mutex_);
    auto it = states_->find(addr);
    if (it == states_->end()) return std::nullopt;
    return it->second.state;
}

std::vector<std::pair<BackendAddr, BackendState>> HealthRegistry::iter_states() const {
    std::shared_lock<std::shared_mutex> lock(*mutex_);
    std::vector<std::pair<BackendAddr, BackendState>> out;
    out.reserve(states_->size());
    for (const auto& [addr, entry] : *states_) {
        out.emplace_back(addr, entry.state);
    }
    return out;
}

std::vector<std::pair<BackendAddr, BackendEntry>> HealthRegistry::get_detailed_entries() const {
    std::shared_lock<std::shared_mutex> lock(*mutex_);
    std::vector<std::pair<BackendAddr, BackendEntry>> out;
    out.reserve(states_->size());
    for (const auto& [addr, entry] : *states_) {
        out.emplace_back(addr, entry);
    }
    return out;
}

size_t HealthRegistry::size() const {
    std::shared_lock<std::shared_mutex> lock(*mutex_);
    return states_->size();
}

bool HealthRegistry::empty() const {
    std::shared_lock<std::shared_mutex> lock(*mutex_);
    return states_->empty();
}

} // namespace l4route::health
