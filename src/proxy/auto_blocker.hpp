#pragma once

#include "common/net_utils.hpp"

#include <asio/ip/address.hpp>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace l4route::proxy {

class AutoBlocker {
public:
    explicit AutoBlocker(std::filesystem::path persistence_path);

    bool check_blocked(const asio::ip::address& ip);
    bool record_violation(const asio::ip::address& ip);
    void promote_to_permanent(const asio::ip::address& ip);
    bool unblock(const asio::ip::address& ip);

    /// Returns sorted list of (ip, label, remaining_seconds)
    std::vector<std::tuple<std::string, std::string, uint64_t>> get_blocked_list();

    // Helper for unit testing escalation
    void force_temp_expiry_for_test(const asio::ip::address& ip, std::chrono::steady_clock::time_point expiry, size_t level);

private:
    void save_to_disk();

    struct ViolationState {
        size_t count = 0;
        std::chrono::steady_clock::time_point window_start;
    };

    struct TempBlock {
        std::chrono::steady_clock::time_point expiry;
        size_t level = 1;
    };

    std::mutex mutex_;
    std::unordered_map<asio::ip::address, ViolationState, IpAddressHash> violation_counts_;
    std::unordered_map<asio::ip::address, TempBlock, IpAddressHash> temporary_blocks_;
    std::unordered_set<asio::ip::address, IpAddressHash> permanent_blocks_;
    std::unordered_map<asio::ip::address, size_t, IpAddressHash> ban_levels_;

    std::filesystem::path persistence_path_;
    std::mutex disk_mutex_;
};

} // namespace l4route::proxy
