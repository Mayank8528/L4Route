#include "geoip/geoip.hpp"
#include "common/logger.hpp"

#include <algorithm>
#include <cctype>

namespace l4route::geoip {

std::vector<IpNetworkRange> resolve_country_subnets(const std::string& country_code) {
    std::string code_upper = country_code;
    while (!code_upper.empty() && std::isspace(static_cast<unsigned char>(code_upper.front()))) code_upper.erase(code_upper.begin());
    while (!code_upper.empty() && std::isspace(static_cast<unsigned char>(code_upper.back()))) code_upper.pop_back();
    std::transform(code_upper.begin(), code_upper.end(), code_upper.begin(),
                   [](unsigned char c) { return static_cast<char>(std::toupper(c)); });

    std::vector<const char*> cidrs;
    if (code_upper == "CN") {
        cidrs = {
            "1.0.1.0/24", "1.0.2.0/23", "1.0.8.0/21", "1.1.0.0/16",
            "14.116.0.0/14", "27.8.0.0/13", "36.96.0.0/11", "42.0.0.0/10",
            "58.14.0.0/15", "59.32.0.0/11", "60.0.0.0/11", "61.128.0.0/10"
        };
    } else if (code_upper == "RU") {
        cidrs = {
            "5.16.0.0/12", "31.13.0.0/16", "37.44.0.0/13", "46.0.0.0/11",
            "77.34.0.0/15", "78.24.0.0/13", "79.120.0.0/13", "80.64.0.0/12"
        };
    } else if (code_upper == "US") {
        cidrs = {
            "3.0.0.0/8", "12.0.0.0/8", "13.64.0.0/11", "15.176.0.0/12",
            "24.0.0.0/11", "38.0.0.0/8", "40.74.0.0/15", "50.0.0.0/10"
        };
    } else if (code_upper == "IN") {
        cidrs = {
            "14.139.0.0/16", "27.56.0.0/13", "49.32.0.0/11", "103.21.244.0/22",
            "106.192.0.0/11", "115.110.0.0/13", "117.192.0.0/10", "122.160.0.0/11"
        };
    } else if (code_upper == "DE") {
        cidrs = {
            "5.9.0.0/16", "31.16.0.0/14", "46.8.0.0/13", "78.46.0.0/15",
            "84.118.0.0/13", "88.64.0.0/11", "91.0.0.0/10", "178.0.0.0/11"
        };
    } else if (code_upper == "GB" || code_upper == "UK") {
        cidrs = {
            "2.24.0.0/11", "25.0.0.0/8", "31.48.0.0/13", "51.0.0.0/10",
            "80.0.0.0/12", "81.128.0.0/11", "82.0.0.0/11", "86.0.0.0/11"
        };
    } else if (code_upper == "JP") {
        cidrs = {
            "1.21.0.0/16", "14.0.0.0/11", "27.80.0.0/12", "49.96.0.0/11",
            "60.32.0.0/11", "61.112.0.0/12", "114.144.0.0/11", "126.0.0.0/9"
        };
    } else if (code_upper == "BR") {
        cidrs = {
            "45.160.0.0/11", "177.0.0.0/10", "179.96.0.0/11", "186.192.0.0/10",
            "187.0.0.0/9", "189.0.0.0/9", "191.0.0.0/9", "200.96.0.0/11"
        };
    } else if (code_upper == "TEST" || code_upper == "LOCAL" || code_upper == "XX") {
        cidrs = {
            "127.0.0.0/8", "10.0.0.0/8", "192.168.0.0/16"
        };
    }

    std::vector<IpNetworkRange> ranges;
    for (const char* cidr : cidrs) {
        if (auto parsed = IpNetworkRange::parse(cidr)) {
            ranges.push_back(*parsed);
        }
    }

    if (!ranges.empty()) {
        l4route::log::info("Resolved GeoIP country code to subnets", {
            {"country", code_upper},
            {"subnet_count", std::to_string(ranges.size())}
        });
    }
    return ranges;
}

} // namespace l4route::geoip
