#include "proxy/rate_limiter.hpp"
#include "common/logger.hpp"

#include <algorithm>

namespace l4route::proxy {

RateLimiter::RateLimiter(config::RateLimitConfig cfg) : config_(cfg) {
    cleanup_thread_ = std::thread([this]() { cleanup_loop(); });
}

RateLimiter::~RateLimiter() {
    stop_requested_.store(true, std::memory_order_release);
    if (cleanup_thread_.joinable()) {
        cleanup_thread_.join();
    }
}

void RateLimiter::update_config(config::RateLimitConfig new_cfg) {
    std::unique_lock<std::shared_mutex> lock(cfg_mutex_);
    config_ = new_cfg;
}

bool RateLimiter::check_and_increment(const asio::ip::address& ip) {
    config::RateLimitConfig cfg;
    {
        std::shared_lock<std::shared_mutex> lock(cfg_mutex_);
        cfg = config_;
    }

    if (!cfg.enabled) {
        return true;
    }

    const auto now = std::chrono::steady_clock::now();
    const double capacity = static_cast<double>(cfg.max_conns_per_ip);
    const double refill_rate = (cfg.window_ms > 0)
        ? capacity / (static_cast<double>(cfg.window_ms) / 1000.0)
        : capacity;

    std::lock_guard<std::mutex> lock(state_mutex_);
    auto it = state_.find(ip);
    if (it == state_.end()) {
        TokenBucket b;
        b.tokens = capacity;
        b.capacity = capacity;
        b.last_refill = now;
        b.last_access = now;
        it = state_.emplace(ip, b).first;
    }

    TokenBucket& bucket = it->second;
    if (capacity > bucket.capacity) {
        bucket.tokens += (capacity - bucket.capacity);
        bucket.capacity = capacity;
    } else if (capacity < bucket.capacity) {
        bucket.capacity = capacity;
        bucket.tokens = std::min(bucket.tokens, capacity);
    }

    const double elapsed_secs = std::chrono::duration<double>(now - bucket.last_refill).count();
    bucket.tokens = std::min(capacity, bucket.tokens + elapsed_secs * refill_rate);
    bucket.last_refill = now;
    bucket.last_access = now;

    if (bucket.tokens >= 1.0) {
        bucket.tokens -= 1.0;
        return true;
    }

    l4route::log::debug("rate limiter: rejected (out of tokens)", {
        {"ip", ip.to_string()},
        {"capacity", std::to_string(cfg.max_conns_per_ip)}
    });
    return false;
}

void RateLimiter::cleanup_loop() {
    while (!stop_requested_.load(std::memory_order_acquire)) {
        uint64_t window_ms = 1000;
        {
            std::shared_lock<std::shared_mutex> lock(cfg_mutex_);
            if (config_.enabled && config_.window_ms > 0) {
                window_ms = config_.window_ms;
            }
        }

        const auto cleanup_interval = std::chrono::milliseconds(window_ms * 2);
        const auto expiry_threshold = std::chrono::milliseconds(window_ms * 4);

        // Sleep in small increments so destructor exits quickly
        auto slept = std::chrono::milliseconds(0);
        while (slept < cleanup_interval && !stop_requested_.load(std::memory_order_acquire)) {
            auto chunk = std::min(std::chrono::milliseconds(100), cleanup_interval - slept);
            std::this_thread::sleep_for(chunk);
            slept += chunk;
        }
        if (stop_requested_.load(std::memory_order_acquire)) break;

        const auto now = std::chrono::steady_clock::now();
        std::lock_guard<std::mutex> lock(state_mutex_);
        for (auto it = state_.begin(); it != state_.end();) {
            if ((now - it->second.last_access) >= expiry_threshold) {
                it = state_.erase(it);
            } else {
                ++it;
            }
        }
    }
}

} // namespace l4route::proxy
