// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Slick Quant
// https://github.com/SlickQuant/alpaca-cpp
//
// A stream destroyed while its socket's thread is still inside a callback. The old shutdown()
// only started the socket's close and returned, so the callback ran on into a freed stream.
// A refused connect() makes that easy to hit: it returns before the error handler has run.

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <utility>

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/beast/core/flat_buffer.hpp>
#include <boost/beast/websocket.hpp>

#include <alpaca/streaming/stream_base.hpp>

namespace alpaca::tests {

namespace {

namespace asio = boost::asio;
namespace websocket = boost::beast::websocket;

/// Accepts one WebSocket client on loopback, answers its first frame with `reply`, then reads
/// until the client hangs up.
class refusing_server {
public:
    explicit refusing_server(std::string reply)
        : reply_(std::move(reply)), thread_([this] { serve(); }) {}

    ~refusing_server() { thread_.join(); }

    unsigned short port() const { return port_; }

private:
    void serve() {
        boost::system::error_code ec;
        asio::ip::tcp::socket socket(ioc_);
        acceptor_.accept(socket, ec);
        if (ec) {
            return;
        }
        websocket::stream<asio::ip::tcp::socket> ws(std::move(socket));
        ws.accept(ec);
        boost::beast::flat_buffer buffer;
        if (!ec) {
            ws.read(buffer, ec);
        }
        if (!ec) {
            ws.text(true);
            ws.write(asio::buffer(reply_), ec);
        }
        while (!ec) {
            buffer.clear();
            ws.read(buffer, ec);
        }
    }

    asio::io_context ioc_;
    asio::ip::tcp::acceptor acceptor_{ioc_, {asio::ip::make_address("127.0.0.1"), 0}};
    unsigned short port_ = acceptor_.local_endpoint().port();
    std::string reply_;
    std::thread thread_;
};

/// Reports every frame as an error, through a handler that is still running when connect()
/// gives up on the refusal.
class slow_refusal : public detail::stream_base {
public:
    slow_refusal(std::string url, std::shared_ptr<std::atomic_bool> handled)
        : stream_base(std::move(url), credentials("PKTEST", "secret")) {
        set_reconnect_policy({.enabled = false});
        on_error([handled = std::move(handled)](const stream_error &) {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            handled->store(true);
        });
    }
    ~slow_refusal() override { shutdown(); }

protected:
    void on_ready() override {}
    void handle_payload(const detail::json &) override { report_error({401, "unauthorized"}); }
};

}   // namespace

TEST(StreamLifetime, ShutdownWaitsForARunningCallback) {
    refusing_server server(R"({"stream":"authorization","data":{"status":"unauthorized"}})");
    const auto handled = std::make_shared<std::atomic_bool>(false);
    {
        slow_refusal stream("ws://127.0.0.1:" + std::to_string(server.port()) + "/stream", handled);
        // report_error() releases connect() before it calls the handler.
        EXPECT_FALSE(stream.connect(std::chrono::seconds(5)));
    }
    EXPECT_TRUE(handled->load()) << "the stream was destroyed under its running error handler";
}

}   // namespace alpaca::tests
