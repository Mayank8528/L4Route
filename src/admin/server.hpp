#pragma once

#include "admin/events.hpp"
#include "config/config.hpp"
#include "health/registry.hpp"
#include "proxy/auto_blocker.hpp"
#include "proxy/listener.hpp"

#include <httplib.h>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

namespace l4route::admin {

void set_shared_state(
    std::shared_ptr<config::ConfigStore> config_store,
    std::shared_ptr<std::mutex> health_mutex,
    std::shared_ptr<proxy::HealthMap> health_map,
    std::shared_ptr<proxy::AutoBlocker> auto_blocker);

void register_admin_routes(httplib::Server& server, const std::optional<std::string>& api_key);

} // namespace l4route::admin
