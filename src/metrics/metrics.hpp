#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace l4route::metrics {

inline constexpr const char* ACTIVE_CONNS = "gateway_active_connections";
inline constexpr const char* BYTES_ROUTED_TOTAL = "gateway_bytes_routed_total";
inline constexpr const char* BACKEND_HEALTH = "gateway_backend_health";
inline constexpr const char* CONNECT_ERRORS_TOTAL = "gateway_connect_errors_total";
inline constexpr const char* REJECTED_CONNECTIONS_TOTAL = "gateway_rejected_connections_total";
inline constexpr const char* CONN_DURATION_SECONDS = "gateway_connection_duration_seconds";
inline constexpr const char* DIAL_DURATION_SECONDS = "gateway_backend_dial_duration_seconds";

void init();

void inc_active_connections();
void dec_active_connections();
void set_active_connections(int64_t n);

void inc_connect_error();
void inc_connect_error_with_reason(std::string_view reason);

void inc_rejected();
void inc_rejected_with_reason(std::string_view reason);

void observe_bytes(std::string_view direction, uint64_t n);
void observe_connection_duration(double duration_secs);
void observe_dial_duration(double duration_secs);
void set_backend_health(std::string_view addr, bool up);

std::string render_prometheus();

} // namespace l4route::metrics
