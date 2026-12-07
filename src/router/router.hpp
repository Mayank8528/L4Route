#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>

namespace l4route::router {

/// Routes an incoming connection to a service pool ID.
class Router {
public:
    virtual ~Router() = default;
    virtual std::optional<std::string> resolve(uint16_t local_port,
                                               const std::optional<std::string>& sni_hostname) const = 0;
};

class StaticPortRouter final : public Router {
public:
    explicit StaticPortRouter(std::unordered_map<uint16_t, std::string> entries)
        : entries_(std::move(entries)) {}

    std::optional<std::string> resolve(uint16_t local_port,
                                       const std::optional<std::string>&) const override {
        auto it = entries_.find(local_port);
        if (it != entries_.end()) return it->second;
        return std::nullopt;
    }

private:
    std::unordered_map<uint16_t, std::string> entries_;
};

} // namespace l4route::router
