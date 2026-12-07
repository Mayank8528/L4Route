#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/ip/udp.hpp>
#include <asio/write.hpp>
#include <array>
#include <cstdint>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace {

class TcpSession : public std::enable_shared_from_this<TcpSession> {
public:
    explicit TcpSession(asio::ip::tcp::socket sock, uint16_t port)
        : sock_(std::move(sock)), port_(port) {}

    void start() {
        auto msg = std::make_shared<std::string>(
            "hello-from-dummy-backend port=" + std::to_string(port_) + "\n");
        auto self = shared_from_this();
        asio::async_write(sock_, asio::buffer(*msg),
            [self, msg](const asio::error_code& ec, size_t) {
                if (!ec) {
                    self->drain();
                }
            });
    }

private:
    void drain() {
        auto self = shared_from_this();
        sock_.async_read_some(asio::buffer(buf_),
            [self](const asio::error_code& ec, size_t n) {
                if (ec || n == 0) return;
                self->drain();
            });
    }

    asio::ip::tcp::socket sock_;
    uint16_t port_;
    std::array<uint8_t, 4096> buf_{};
};

class TcpServer {
public:
    TcpServer(asio::io_context& io, uint16_t port)
        : acceptor_(io, asio::ip::tcp::endpoint(asio::ip::address_v4::any(), port)),
          port_(port) {}

    void start() { do_accept(); }

private:
    void do_accept() {
        acceptor_.async_accept([this](const asio::error_code& ec, asio::ip::tcp::socket sock) {
            if (!ec) {
                std::make_shared<TcpSession>(std::move(sock), port_)->start();
            }
            do_accept();
        });
    }

    asio::ip::tcp::acceptor acceptor_;
    uint16_t port_;
};

class UdpServer {
public:
    UdpServer(asio::io_context& io, uint16_t port)
        : sock_(io, asio::ip::udp::endpoint(asio::ip::address_v4::any(), port)),
          port_(port) {}

    void start() { do_recv(); }

private:
    void do_recv() {
        sock_.async_receive_from(asio::buffer(buf_), remote_,
            [this](const asio::error_code& ec, size_t) {
                if (!ec) {
                    auto reply = std::make_shared<std::string>(
                        "hello-from-dummy-udp-backend port=" + std::to_string(port_) + "\n");
                    sock_.async_send_to(asio::buffer(*reply), remote_,
                        [reply](const asio::error_code&, size_t) {});
                }
                do_recv();
            });
    }

    asio::ip::udp::socket sock_;
    uint16_t port_;
    asio::ip::udp::endpoint remote_;
    std::array<uint8_t, 65535> buf_{};
};

} // namespace

int main(int argc, char** argv) {
    bool is_udp = false;
    uint16_t port = 0;
    bool has_port = false;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--udp" || arg == "-u") {
            is_udp = true;
        } else {
            try {
                unsigned long p = std::stoul(arg);
                if (p > 0 && p <= 65535) {
                    port = static_cast<uint16_t>(p);
                    has_port = true;
                }
            } catch (...) {}
        }
    }

    if (!has_port) {
        std::cerr << "usage: dummy_backend <port> [--udp]\n";
        return 1;
    }

    try {
        asio::io_context io;
        if (is_udp) {
            UdpServer srv(io, port);
            srv.start();
            std::cerr << "dummy UDP backend listening on 0.0.0.0:" << port << "\n";
            io.run();
        } else {
            TcpServer srv(io, port);
            srv.start();
            std::cerr << "dummy TCP backend listening on 0.0.0.0:" << port << "\n";
            unsigned int threads = std::max(2u, std::thread::hardware_concurrency());
            std::vector<std::thread> pool;
            for (unsigned int i = 1; i < threads; ++i) {
                pool.emplace_back([&io]() { io.run(); });
            }
            io.run();
            for (auto& t : pool) t.join();
        }
    } catch (const std::exception& e) {
        std::cerr << "FATAL: " << e.what() << "\n";
        return 1;
    }
    return 0;
}
