#pragma once

#include "common/net_utils.hpp"
#include "config/types.hpp"

#include <asio/ip/address.hpp>
#include <atomic>
#include <chrono>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <unordered_map>

namespace l4route::proxy {

class RateLimiter {
public:
    explicit RateLimiter(config::RateLimitConfig cfg);
    ~RateLimiter();

    void update_config(config::RateLimitConfig new_cfg);
    bool check_and_increment(const asio::ip::address& ip);

private:
    struct TokenBucket {
        double tokens = 0.0;
        double capacity = 0.0;
        std::chrono::steady_clock::time_point last_refill;
        std::chrono::steady_clock::time_point last_access;
    };

    void cleanup_loop();

    mutable std::shared_mutex cfg_mutex_;
    config::RateLimitConfig config_;

    std::mutex state_mutex_;
    std::unordered_map<asio::ip::address, TokenBucket, IpAddressHash> state_;

    std::atomic<bool> stop_requested_{false};
    std::thread cleanup_thread_;
};

} // namespace l4route::proxy
