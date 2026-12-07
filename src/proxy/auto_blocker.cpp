#include "proxy/auto_blocker.hpp"
#include "admin/events.hpp"
#include "common/logger.hpp"

#include <algorithm>
#include <fstream>
#include <nlohmann/json.hpp>
#include <sstream>

namespace l4route::proxy {

AutoBlocker::AutoBlocker(std::filesystem::path persistence_path)
    : persistence_path_(std::move(persistence_path)) {
    std::error_code ec;
    if (std::filesystem::exists(persistence_path_, ec)) {
        std::ifstream ifs(persistence_path_);
        if (ifs.is_open()) {
            try {
                nlohmann::json j;
                ifs >> j;
                if (j.contains("permanent_ips") && j["permanent_ips"].is_array()) {
                    for (const auto& item : j["permanent_ips"]) {
                        if (item.is_string()) {
                            asio::error_code addr_ec;
                            auto ip = asio::ip::make_address(item.get<std::string>(), addr_ec);
                            if (!addr_ec) {
                                permanent_blocks_.insert(ip);
                            }
                        }
                    }
                    l4route::log::info("Loaded persistent blacklist entries from file", {
                        {"count", std::to_string(permanent_blocks_.size())},
                        {"path", persistence_path_.string()}
                    });
                }
            } catch (...) {
                // Ignore malformed persistence file
            }
        }
    }
}

bool AutoBlocker::check_blocked(const asio::ip::address& ip) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (permanent_blocks_.find(ip) != permanent_blocks_.end()) {
        return true;
    }

    auto it = temporary_blocks_.find(ip);
    if (it != temporary_blocks_.end()) {
        if (std::chrono::steady_clock::now() < it->second.expiry) {
            return true;
        }
        temporary_blocks_.erase(it);
    }
    return false;
}

bool AutoBlocker::record_violation(const asio::ip::address& ip) {
    bool trigger_ban = false;
    size_t ban_level = 0;
    const auto now = std::chrono::steady_clock::now();

    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (permanent_blocks_.find(ip) != permanent_blocks_.end()) {
            return false;
        }
        auto tb = temporary_blocks_.find(ip);
        if (tb != temporary_blocks_.end()) {
            if (now < tb->second.expiry) {
                return false;
            }
            temporary_blocks_.erase(tb);
        }

        auto& vs = violation_counts_[ip];
        if (vs.count == 0 || (now - vs.window_start) > std::chrono::seconds(10)) {
            vs.count = 1;
            vs.window_start = now;
        } else {
            vs.count += 1;
            if (vs.count >= 5) {
                trigger_ban = true;
                vs.count = 0;
            }
        }

        if (trigger_ban) {
            ban_level = ++ban_levels_[ip];
            if (ban_level == 1) {
                temporary_blocks_[ip] = TempBlock{now + std::chrono::minutes(5), 1};
            } else if (ban_level == 2) {
                temporary_blocks_[ip] = TempBlock{now + std::chrono::minutes(30), 2};
            } else if (ban_level == 3) {
                temporary_blocks_[ip] = TempBlock{now + std::chrono::hours(12), 3};
            } else {
                temporary_blocks_.erase(ip);
                permanent_blocks_.insert(ip);
            }
        }
    }

    if (!trigger_ban) return false;

    if (ban_level == 1) {
        l4route::log::warn("IP temporarily blocked for 5 minutes due to rate limit abuse", {{"ip", ip.to_string()}, {"level", "1"}});
        l4route::admin::log_event("WARN", std::nullopt, "IP " + ip.to_string() + " blocked for 5m (Level 1 ban)");
    } else if (ban_level == 2) {
        l4route::log::warn("IP temporarily blocked for 30 minutes due to repeated abuse", {{"ip", ip.to_string()}, {"level", "2"}});
        l4route::admin::log_event("WARN", std::nullopt, "IP " + ip.to_string() + " blocked for 30m (Level 2 ban)");
    } else if (ban_level == 3) {
        l4route::log::warn("IP temporarily blocked for 12 hours", {{"ip", ip.to_string()}, {"level", "3"}});
        l4route::admin::log_event("ERROR", std::nullopt, "IP " + ip.to_string() + " blocked for 12h (Level 3 ban)");
    } else {
        l4route::log::warn("IP has been permanently blocked", {{"ip", ip.to_string()}});
        l4route::admin::log_event("ERROR", std::nullopt, "IP " + ip.to_string() + " blocked PERMANENTLY due to continuous abuse");
        save_to_disk();
    }
    return true;
}

void AutoBlocker::promote_to_permanent(const asio::ip::address& ip) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        temporary_blocks_.erase(ip);
        permanent_blocks_.insert(ip);
    }
    l4route::log::warn("IP has been permanently blocked", {{"ip", ip.to_string()}});
    l4route::admin::log_event("ERROR", std::nullopt, "IP " + ip.to_string() + " blocked PERMANENTLY due to continuous abuse");
    save_to_disk();
}

bool AutoBlocker::unblock(const asio::ip::address& ip) {
    bool removed_temp = false;
    bool removed_perm = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        removed_temp = temporary_blocks_.erase(ip) > 0;
        removed_perm = permanent_blocks_.erase(ip) > 0;
        violation_counts_.erase(ip);
        ban_levels_.erase(ip);
    }
    if (removed_perm) {
        save_to_disk();
    }
    return removed_temp || removed_perm;
}

std::vector<std::tuple<std::string, std::string, uint64_t>> AutoBlocker::get_blocked_list() {
    std::vector<std::tuple<std::string, std::string, uint64_t>> list;
    const auto now = std::chrono::steady_clock::now();

    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& ip : permanent_blocks_) {
        list.emplace_back(ip.to_string(), "Permanent", 0);
    }
    for (const auto& [ip, tb] : temporary_blocks_) {
        if (tb.expiry > now) {
            auto rem = std::chrono::duration_cast<std::chrono::seconds>(tb.expiry - now).count();
            list.emplace_back(ip.to_string(), "Temporary (Level " + std::to_string(tb.level) + ")", static_cast<uint64_t>(rem));
        }
    }
    std::sort(list.begin(), list.end(), [](const auto& a, const auto& b) {
        return std::get<0>(a) < std::get<0>(b);
    });
    return list;
}

void AutoBlocker::force_temp_expiry_for_test(const asio::ip::address& ip,
                                             std::chrono::steady_clock::time_point expiry,
                                             size_t level) {
    std::lock_guard<std::mutex> lock(mutex_);
    temporary_blocks_[ip] = TempBlock{expiry, level};
}

void AutoBlocker::save_to_disk() {
    std::lock_guard<std::mutex> disk_lock(disk_mutex_);

    std::error_code ec;
    if (persistence_path_.has_parent_path()) {
        std::filesystem::create_directories(persistence_path_.parent_path(), ec);
    }

    std::vector<std::string> perm_ips;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        perm_ips.reserve(permanent_blocks_.size());
        for (const auto& ip : permanent_blocks_) {
            perm_ips.push_back(ip.to_string());
        }
    }
    std::sort(perm_ips.begin(), perm_ips.end());

    nlohmann::json j;
    j["permanent_ips"] = perm_ips;

    std::ofstream ofs(persistence_path_, std::ios::trunc);
    if (!ofs.is_open()) {
        l4route::log::warn("Failed to write persistent blacklist to disk", {{"path", persistence_path_.string()}});
        return;
    }
    ofs << j.dump(2) << '\n';
}

} // namespace l4route::proxy
