#pragma once

#include <optional>
#include <string>

namespace l4route::admin {

void log_event(const std::string& severity,
               const std::optional<std::string>& service,
               const std::string& message);

void update_reload_status(bool success, const std::optional<std::string>& error);

} // namespace l4route::admin
