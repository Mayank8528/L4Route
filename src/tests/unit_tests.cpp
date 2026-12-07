#include "common/net_utils.hpp"
#include "config/config.hpp"
#include "health/registry.hpp"
#include "loadbalancer/load_balancer.hpp"
#include "metrics/metrics.hpp"
#include "proxy/auto_blocker.hpp"
#include "proxy/rate_limiter.hpp"
#include "router/router.hpp"
#include "router/sni.hpp"

#include <cassert>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <thread>
#include <vector>

using namespace l4route;

namespace {

void test_cidr_parsing() {
    auto r1 = IpNetworkRange::parse("192.168.1.50");
    assert(r1.has_value());
    assert(r1->contains(asio::ip::make_address("192.168.1.50")));
    assert(!r1->contains(asio::ip::make_address("192.168.1.51")));

    auto r2 = IpNetworkRange::parse("192.168.1.0/24");
    assert(r2.has_value());
    assert(r2->contains(asio::ip::make_address("192.168.1.50")));
    assert(r2->contains(asio::ip::make_address("192.168.1.254")));
    assert(!r2->contains(asio::ip::make_address("192.168.2.1")));

    auto r3 = IpNetworkRange::parse("2001:db8::/32");
    assert(r3.has_value());
    assert(r3->contains(asio::ip::make_address("2001:db8:abcd::1")));
    assert(!r3->contains(asio::ip::make_address("2001:db9::1")));

    assert(!IpNetworkRange::parse("abc").has_value());
    assert(!IpNetworkRange::parse("192.168.1.1/33").has_value());
    assert(!IpNetworkRange::parse("2001:db8::/129").has_value());
}

void test_env_expansion() {
#ifdef _WIN32
    _putenv_s("TEST_GATEWAY_PORT", "9999");
#else
    setenv("TEST_GATEWAY_PORT", "9999", 1);
#endif
    std::string raw = "port: ${TEST_GATEWAY_PORT}\ndefault_port: ${UNSET_VAR:-8080}";
    std::string expanded = config::expand_env_vars(raw);
    assert(expanded == "port: 9999\ndefault_port: 8080");
}

void test_sni_parsing_and_routing() {
    assert(router::matches_wildcard("*.example.com", "api.example.com"));
    assert(!router::matches_wildcard("*.example.com", "example.com"));

    router::SniRouter sni({
        {"exact.example.com", "exact-svc"},
        {"*.wildcard.com", "wildcard-svc"}
    });
    assert(sni.resolve(0, std::string("exact.example.com")) == "exact-svc");
    assert(sni.resolve(0, std::string("api.wildcard.com")) == "wildcard-svc");
    assert(!sni.resolve(0, std::string("unknown.com")).has_value());

    // Mock ClientHello for "test.example.com"
    std::vector<uint8_t> ch = {
        0x16, 0x03, 0x03, 0x00, 0x00,
        0x01, 0x00, 0x00, 0x00, 0x03, 0x03
    };
    ch.insert(ch.end(), 32, 0x00); // Random
    ch.push_back(0); // Session ID len
    ch.push_back(0x00); ch.push_back(0x02); // Cipher suites len
    ch.push_back(0xc0); ch.push_back(0x2b);
    ch.push_back(0x01); ch.push_back(0x00); // Compression
    ch.push_back(0x00); ch.push_back(0x19); // Extensions len
    ch.push_back(0x00); ch.push_back(0x00); // SNI ext
    ch.push_back(0x00); ch.push_back(0x15); // Ext len
    ch.push_back(0x00); ch.push_back(0x13); // List len
    ch.push_back(0x00); // Hostname type
    ch.push_back(0x00); ch.push_back(0x10); // Name len = 16
    const std::string host = "test.example.com";
    ch.insert(ch.end(), host.begin(), host.end());

    size_t rec_len = ch.size() - 5;
    ch[3] = static_cast<uint8_t>(rec_len >> 8);
    ch[4] = static_cast<uint8_t>(rec_len & 0xFF);
    size_t hs_len = ch.size() - 9;
    ch[7] = static_cast<uint8_t>(hs_len >> 8);
    ch[8] = static_cast<uint8_t>(hs_len & 0xFF);

    auto parsed = router::parse_sni_extension(ch);
    assert(parsed == "test.example.com");
    assert(!router::parse_sni_extension(ch.data(), 20).has_value());
}

void test_load_balancers() {
    auto b1 = *BackendAddr::parse("127.0.0.1:10001");
    auto b2 = *BackendAddr::parse("127.0.0.1:10002");
    std::vector<BackendAddr> addrs{b1, b2};
    auto reg = health::new_health_registry(addrs);

    loadbalancer::RoundRobin rr;
    auto p1 = rr.pick("svc-a", addrs, *reg, std::nullopt);
    auto p2 = rr.pick("svc-a", addrs, *reg, std::nullopt);
    assert(p1.has_value() && p2.has_value() && *p1 != *p2);

    loadbalancer::LeastConnections lc;
    lc.on_connection_start(b1);
    assert(lc.pick("svc", addrs, *reg, std::nullopt) == b2);
    lc.on_connection_end(b1);

    loadbalancer::IpHash iph;
    auto ip = asio::ip::make_address("192.168.1.10");
    auto first = iph.pick("svc", addrs, *reg, ip);
    for (int i = 0; i < 5; ++i) {
        assert(iph.pick("svc", addrs, *reg, ip) == first);
    }

    reg->mark_down(b1);
    assert(rr.pick("svc-a", addrs, *reg, std::nullopt) == b2);
    assert(lc.pick("svc", addrs, *reg, std::nullopt) == b2);
    assert(iph.pick("svc", addrs, *reg, ip) == b2);
}

void test_circuit_breaker() {
    auto a = *BackendAddr::parse("127.0.0.1:10001");
    auto reg = health::new_health_registry({a});
    reg->report_failure(a);
    reg->report_failure(a);
    reg->report_failure(a);
    assert(!reg->is_healthy(a)); // Down

    reg->report_success(a);
    assert(reg->is_healthy(a)); // Half-Open

    reg->report_failure(a);
    assert(!reg->is_healthy(a)); // Back to Down

    reg->report_success(a); // Half-Open
    reg->report_success(a); // Up
    assert(reg->is_healthy(a));
}

void test_rate_limiter_and_autoblocker() {
    proxy::RateLimiter rl({true, 2, 100});
    auto ip = asio::ip::make_address("127.0.0.1");
    assert(rl.check_and_increment(ip));
    assert(rl.check_and_increment(ip));
    assert(!rl.check_and_increment(ip));
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    assert(rl.check_and_increment(ip));

    std::filesystem::path p = "config/blocked_ips_cpp_test.json";
    std::filesystem::remove(p);
    proxy::AutoBlocker ab(p);
    auto bad_ip = asio::ip::make_address("5.6.7.8");
    for (int i = 0; i < 4; ++i) {
        assert(!ab.record_violation(bad_ip));
    }
    assert(ab.record_violation(bad_ip)); // 5th triggers Level 1
    assert(ab.check_blocked(bad_ip));
    assert(ab.unblock(bad_ip));
    assert(!ab.check_blocked(bad_ip));
    std::filesystem::remove(p);
}

void test_metrics_render() {
    metrics::init();
    metrics::inc_connect_error_with_reason("dial_timeout");
    metrics::inc_rejected_with_reason("pool_exhausted");
    std::string text = metrics::render_prometheus();
    assert(text.find("reason=\"dial_timeout\"") != std::string::npos);
    assert(text.find("reason=\"pool_exhausted\"") != std::string::npos);
}

} // namespace

int main() {
    test_cidr_parsing();
    test_env_expansion();
    test_sni_parsing_and_routing();
    test_load_balancers();
    test_circuit_breaker();
    test_rate_limiter_and_autoblocker();
    test_metrics_render();
    std::cout << "All C++ unit tests passed!\n";
    return 0;
}
