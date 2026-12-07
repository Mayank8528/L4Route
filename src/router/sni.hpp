#pragma once

#include "router/router.hpp"
#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace l4route::router {

class SniRouter final : public Router {
public:
    SniRouter() = default;
    explicit SniRouter(std::unordered_map<std::string, std::string> rules)
        : rules_(std::move(rules)) {}

    std::optional<std::string> resolve(uint16_t local_port,
                                       const std::optional<std::string>& sni_hostname) const override;

    const std::unordered_map<std::string, std::string>& rules() const noexcept { return rules_; }

private:
    std::unordered_map<std::string, std::string> rules_;
};

/// Parse TLS ClientHello SNI extension from raw peeked bytes.
/// Returns std::nullopt if incomplete or not a valid ClientHello with SNI.
std::optional<std::string> parse_sni_extension(const uint8_t* data, size_t len);

inline std::optional<std::string> parse_sni_extension(const std::vector<uint8_t>& data) {
    return parse_sni_extension(data.data(), data.size());
}

bool matches_wildcard(const std::string& pattern, const std::string& hostname);

} // namespace l4route::router
