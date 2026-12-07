#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/read.hpp>
#include <asio/steady_timer.hpp>
#include <asio/write.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <memory>
#include <mutex>
#include <numeric>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

struct BenchmarkArgs {
    std::vector<uint16_t> ports = {9001, 9002};
    size_t total = 1000;
    size_t concurrency = 100;
    bool bypass_rate_limit = false;
    uint64_t timeout_secs = 30;
};

BenchmarkArgs parse_args(int argc, char** argv) {
    BenchmarkArgs args;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if ((a == "--ports" || a == "-p") && i + 1 < argc) {
            args.ports.clear();
            std::stringstream ss(argv[++i]);
            std::string item;
            while (std::getline(ss, item, ',')) {
                args.ports.push_back(static_cast<uint16_t>(std::stoul(item)));
            }
        } else if ((a == "--total" || a == "-n") && i + 1 < argc) {
            args.total = std::stoull(argv[++i]);
        } else if ((a == "--concurrency" || a == "-c") && i + 1 < argc) {
            args.concurrency = std::stoull(argv[++i]);
        } else if (a == "--bypass-rate-limit") {
            args.bypass_rate_limit = true;
        } else if ((a == "--timeout" || a == "-t") && i + 1 < argc) {
            args.timeout_secs = std::stoull(argv[++i]);
        }
    }
    return args;
}

} // namespace

int main(int argc, char** argv) {
    BenchmarkArgs args = parse_args(argc, argv);

    std::cout << "============================================================\n";
    std::cout << "               L4ROUTE NATIVE C++ BENCHMARK TOOL\n";
    std::cout << "============================================================\n";
    std::cout << "Concurrency:          " << args.concurrency << "\n";
    std::cout << "Total Connections:    " << args.total << "\n";
    std::cout << "Bypass RateLimit:     " << (args.bypass_rate_limit ? "YES (Unique Loopback IPs)" : "NO (Single IP)") << "\n";
    std::cout << "Timeout Limit:        " << args.timeout_secs << " seconds\n";
    std::cout << "============================================================\n";

    asio::io_context io;
    std::atomic<size_t> next_idx{0};
    std::atomic<size_t> success_count{0};
    std::atomic<size_t> fail_count{0};
    std::mutex lat_mutex;
    std::vector<double> latency_ms;
    latency_ms.reserve(args.total);

    auto start_test = std::chrono::steady_clock::now();

    std::function<void()> spawn_one;
    spawn_one = [&]() {
        size_t idx = next_idx.fetch_add(1, std::memory_order_relaxed);
        if (idx >= args.total) return;

        uint16_t port = args.ports[idx % args.ports.size()];
        auto sock = std::make_shared<asio::ip::tcp::socket>(io);
        auto timer = std::make_shared<asio::steady_timer>(io);
        auto done = std::make_shared<std::atomic<bool>>(false);
        auto start_conn = std::chrono::steady_clock::now();

        asio::error_code ec;
        sock->open(asio::ip::tcp::v4(), ec);
        if (args.bypass_rate_limit && !ec) {
            uint8_t a = static_cast<uint8_t>(idx / 250);
            uint8_t b = static_cast<uint8_t>((idx % 250) + 1);
            asio::ip::address_v4::bytes_type bytes{127, 0, a, b};
            sock->bind(asio::ip::tcp::endpoint(asio::ip::address_v4(bytes), 0), ec);
        }

        timer->expires_after(std::chrono::seconds(args.timeout_secs));
        timer->async_wait([sock, done, &fail_count, &spawn_one](const asio::error_code& tec) {
            if (tec) return;
            if (!done->exchange(true)) {
                asio::error_code cec;
                sock->close(cec);
                fail_count.fetch_add(1, std::memory_order_relaxed);
                spawn_one();
            }
        });

        sock->async_connect(asio::ip::tcp::endpoint(asio::ip::address_v4::loopback(), port),
            [sock, timer, done, start_conn, &success_count, &fail_count, &lat_mutex, &latency_ms, &spawn_one](
                const asio::error_code& cec) {
                if (done->load()) return;
                if (cec) {
                    if (!done->exchange(true)) {
                        asio::error_code tec;
                        timer->cancel(tec);
                        fail_count.fetch_add(1, std::memory_order_relaxed);
                        spawn_one();
                    }
                    return;
                }

                auto payload = std::make_shared<std::string>("loadtest_request\n");
                asio::async_write(*sock, asio::buffer(*payload),
                    [sock, timer, done, start_conn, payload, &success_count, &fail_count, &lat_mutex, &latency_ms, &spawn_one](
                        const asio::error_code& wec, size_t) {
                        if (done->load()) return;
                        if (wec) {
                            if (!done->exchange(true)) {
                                asio::error_code tec;
                                timer->cancel(tec);
                                fail_count.fetch_add(1, std::memory_order_relaxed);
                                spawn_one();
                            }
                            return;
                        }

                        auto rbuf = std::make_shared<std::array<uint8_t, 1>>();
                        asio::async_read(*sock, asio::buffer(*rbuf),
                            [sock, timer, done, start_conn, rbuf, &success_count, &fail_count, &lat_mutex, &latency_ms, &spawn_one](
                                const asio::error_code& rec, size_t) {
                                if (!done->exchange(true)) {
                                    asio::error_code tec;
                                    timer->cancel(tec);
                                    asio::error_code cl_ec;
                                    sock->close(cl_ec);
                                    if (!rec) {
                                        double ms = std::chrono::duration<double, std::milli>(
                                            std::chrono::steady_clock::now() - start_conn).count();
                                        {
                                            std::lock_guard<std::mutex> lk(lat_mutex);
                                            latency_ms.push_back(ms);
                                        }
                                        success_count.fetch_add(1, std::memory_order_relaxed);
                                    } else {
                                        fail_count.fetch_add(1, std::memory_order_relaxed);
                                    }
                                    spawn_one();
                                }
                            });
                    });
            });
    };

    const size_t initial = std::min(args.concurrency, args.total);
    for (size_t i = 0; i < initial; ++i) {
        spawn_one();
    }

    unsigned int threads = std::max(2u, std::thread::hardware_concurrency());
    std::vector<std::thread> workers;
    for (unsigned int i = 1; i < threads; ++i) {
        workers.emplace_back([&io]() { io.run(); });
    }
    io.run();
    for (auto& t : workers) t.join();

    double total_secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - start_test).count();
    double throughput = total_secs > 0 ? static_cast<double>(success_count + fail_count) / total_secs : 0.0;

    std::sort(latency_ms.begin(), latency_ms.end());
    double avg = latency_ms.empty() ? 0.0 :
        std::accumulate(latency_ms.begin(), latency_ms.end(), 0.0) / static_cast<double>(latency_ms.size());
    double min_l = latency_ms.empty() ? 0.0 : latency_ms.front();
    double max_l = latency_ms.empty() ? 0.0 : latency_ms.back();
    double p95 = latency_ms.empty() ? 0.0 : latency_ms[static_cast<size_t>(latency_ms.size() * 0.95)];
    double p99 = latency_ms.empty() ? 0.0 : latency_ms[static_cast<size_t>(latency_ms.size() * 0.99)];

    std::cout << std::fixed << std::setprecision(2);
    std::cout << "\n============================================================\n";
    std::cout << "                           BENCHMARK RESULTS\n";
    std::cout << "============================================================\n";
    std::cout << "Total Test Duration: " << std::setprecision(3) << total_secs << " seconds\n";
    std::cout << "Success Rate:        " << success_count.load() << "/" << args.total
              << " (" << std::setprecision(1) << (args.total > 0 ? (100.0 * success_count.load() / args.total) : 0.0) << "%)\n";
    std::cout << std::setprecision(2);
    std::cout << "Throughput:          " << throughput << " requests/sec\n";
    std::cout << "Average Latency:     " << avg << " ms\n";
    std::cout << "Min / Max Latency:   " << min_l << " ms / " << max_l << " ms\n";
    std::cout << "p95 / p99 Latency:   " << p95 << " ms / " << p99 << " ms\n";
    std::cout << "============================================================\n\n";
    return 0;
}
