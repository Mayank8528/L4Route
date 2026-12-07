#pragma once

#include <asio/ip/address.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/ip/udp.hpp>

#include <cstdint>
#include <functional>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <variant>
#include <vector>

namespace l4route {

/// Represents an IPv4/IPv6 socket address (mirrors Rust BackendAddr / SocketAddr).
struct SocketAddr {
    asio::ip::address ip;
    uint16_t port = 0;

    bool operator==(const SocketAddr& other) const noexcept {
        return port == other.port && ip == other.ip;
    }
    bool operator!=(const SocketAddr& other) const noexcept {
        return !(*this == other);
    }
    bool operator<(const SocketAddr& other) const noexcept {
        if (ip != other.ip) return ip < other.ip;
        return port < other.port;
    }

    std::string to_string() const {
        if (ip.is_v6()) {
            return "[" + ip.to_string() + "]:" + std::to_string(port);
        }
        return ip.to_string() + ":" + std::to_string(port);
    }

    asio::ip::tcp::endpoint to_tcp_endpoint() const {
        return asio::ip::tcp::endpoint(ip, port);
    }

    asio::ip::udp::endpoint to_udp_endpoint() const {
        return asio::ip::udp::endpoint(ip, port);
    }

    static std::optional<SocketAddr> parse(const std::string& s) {
        std::string trimmed = s;
        while (!trimmed.empty() && std::isspace(static_cast<unsigned char>(trimmed.front()))) {
            trimmed.erase(trimmed.begin());
        }
        while (!trimmed.empty() && std::isspace(static_cast<unsigned char>(trimmed.back()))) {
            trimmed.pop_back();
        }
        if (trimmed.empty()) return std::nullopt;

        std::string ip_part;
        std::string port_part;

        if (trimmed.front() == '[') {
            auto close_bracket = trimmed.find(']');
            if (close_bracket == std::string::npos) return std::nullopt;
            if (close_bracket + 1 >= trimmed.size() || trimmed[close_bracket + 1] != ':') {
                return std::nullopt;
            }
            ip_part = trimmed.substr(1, close_bracket - 1);
            port_part = trimmed.substr(close_bracket + 2);
        } else {
            auto colon = trimmed.rfind(':');
            if (colon == std::string::npos) return std::nullopt;
            // Reject unbracketed IPv6 with port ambiguity
            if (trimmed.find(':') != colon) return std::nullopt;
            ip_part = trimmed.substr(0, colon);
            port_part = trimmed.substr(colon + 1);
        }

        if (port_part.empty()) return std::nullopt;
        for (char c : port_part) {
            if (!std::isdigit(static_cast<unsigned char>(c))) return std::nullopt;
        }
        unsigned long parsed_port = 0;
        try {
            parsed_port = std::stoul(port_part);
        } catch (...) {
            return std::nullopt;
        }
        if (parsed_port > 65535) return std::nullopt;

        asio::error_code ec;
        auto addr = asio::ip::make_address(ip_part, ec);
        if (ec) return std::nullopt;

        return SocketAddr{addr, static_cast<uint16_t>(parsed_port)};
    }
};

using BackendAddr = SocketAddr;

/// CIDR IP network range supporting IPv4 and IPv6.
struct IpNetworkRange {
    bool is_v6 = false;
    asio::ip::address_v4::bytes_type v4_bytes{};
    asio::ip::address_v6::bytes_type v6_bytes{};
    uint32_t prefix_len = 0;

    static std::optional<IpNetworkRange> parse(const std::string& s, std::string* err_out = nullptr) {
        auto trim = [](std::string str) {
            while (!str.empty() && std::isspace(static_cast<unsigned char>(str.front()))) str.erase(str.begin());
            while (!str.empty() && std::isspace(static_cast<unsigned char>(str.back()))) str.pop_back();
            return str;
        };

        auto slash_pos = s.find('/');
        if (slash_pos != std::string::npos && s.find('/', slash_pos + 1) != std::string::npos) {
            if (err_out) *err_out = "invalid CIDR format: '" + s + "'";
            return std::nullopt;
        }

        std::string ip_str = trim(slash_pos == std::string::npos ? s : s.substr(0, slash_pos));
        if (ip_str.empty()) {
            if (err_out) *err_out = "empty IP/CIDR string";
            return std::nullopt;
        }

        asio::error_code ec;
        auto addr = asio::ip::make_address(ip_str, ec);
        if (ec) {
            if (err_out) *err_out = "invalid IP address '" + ip_str + "': " + ec.message();
            return std::nullopt;
        }

        uint32_t prefix = addr.is_v6() ? 128 : 32;
        if (slash_pos != std::string::npos) {
            std::string prefix_str = trim(s.substr(slash_pos + 1));
            if (prefix_str.empty()) {
                if (err_out) *err_out = "invalid CIDR prefix ''";
                return std::nullopt;
            }
            for (char c : prefix_str) {
                if (!std::isdigit(static_cast<unsigned char>(c))) {
                    if (err_out) *err_out = "invalid CIDR prefix '" + prefix_str + "'";
                    return std::nullopt;
                }
            }
            try {
                prefix = static_cast<uint32_t>(std::stoul(prefix_str));
            } catch (...) {
                if (err_out) *err_out = "invalid CIDR prefix '" + prefix_str + "'";
                return std::nullopt;
            }
        }

        IpNetworkRange r;
        if (addr.is_v4()) {
            if (prefix > 32) {
                if (err_out) *err_out = "invalid IPv4 prefix length: " + std::to_string(prefix);
                return std::nullopt;
            }
            r.is_v6 = false;
            r.v4_bytes = addr.to_v4().to_bytes();
            r.prefix_len = prefix;
        } else {
            if (prefix > 128) {
                if (err_out) *err_out = "invalid IPv6 prefix length: " + std::to_string(prefix);
                return std::nullopt;
            }
            r.is_v6 = true;
            r.v6_bytes = addr.to_v6().to_bytes();
            r.prefix_len = prefix;
        }
        return r;
    }

    bool contains(const asio::ip::address& ip) const noexcept {
        if (!is_v6 && ip.is_v4()) {
            const auto target = ip.to_v4().to_bytes();
            uint32_t ip_u32 = (uint32_t(target[0]) << 24) | (uint32_t(target[1]) << 16) |
                              (uint32_t(target[2]) << 8) | uint32_t(target[3]);
            uint32_t net_u32 = (uint32_t(v4_bytes[0]) << 24) | (uint32_t(v4_bytes[1]) << 16) |
                               (uint32_t(v4_bytes[2]) << 8) | uint32_t(v4_bytes[3]);
            uint32_t mask = (prefix_len == 0) ? 0u : (~0u << (32 - prefix_len));
            return (ip_u32 & mask) == (net_u32 & mask);
        }
        if (is_v6 && ip.is_v6()) {
            const auto target = ip.to_v6().to_bytes();
            uint32_t full_bytes = prefix_len / 8;
            uint32_t rem_bits = prefix_len % 8;
            for (uint32_t i = 0; i < full_bytes; ++i) {
                if (target[i] != v6_bytes[i]) return false;
            }
            if (rem_bits > 0 && full_bytes < 16) {
                uint8_t mask = static_cast<uint8_t>(0xFFu << (8 - rem_bits));
                if ((target[full_bytes] & mask) != (v6_bytes[full_bytes] & mask)) return false;
            }
            return true;
        }
        return false;
    }
};

struct SocketAddrHash {
    size_t operator()(const SocketAddr& addr) const noexcept {
        size_t h1 = std::hash<std::string>{}(addr.ip.to_string());
        size_t h2 = std::hash<uint16_t>{}(addr.port);
        return h1 ^ (h2 + 0x9e3779b97f4a7c15ULL + (h1 << 6) + (h1 >> 2));
    }
};

struct IpAddressHash {
    size_t operator()(const asio::ip::address& addr) const noexcept {
        if (addr.is_v4()) {
            return std::hash<uint32_t>{}(addr.to_v4().to_uint());
        }
        const auto bytes = addr.to_v6().to_bytes();
        size_t h = 14695981039346656037ULL;
        for (uint8_t b : bytes) {
            h ^= b;
            h *= 1099511628211ULL;
        }
        return h;
    }
};

} // namespace l4route
