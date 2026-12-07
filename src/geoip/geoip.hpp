#pragma once

#include "common/net_utils.hpp"
#include <string>
#include <vector>

namespace l4route::geoip {

/// Return the list of CIDR subnets matching a 2-letter ISO country code.
std::vector<IpNetworkRange> resolve_country_subnets(const std::string& country_code);

} // namespace l4route::geoip
