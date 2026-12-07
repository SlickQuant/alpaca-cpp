// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Slick Quant
// https://github.com/SlickQuant/alpaca-cpp

#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <boost/asio/as_tuple.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/asio/write.hpp>
#include <boost/beast/core/flat_buffer.hpp>
#include <boost/beast/http.hpp>

namespace alpaca::tests {

/// A loopback HTTP/1.1 server for offline tests of the REST path. Connections are served
/// concurrently on one thread until the client closes them, so connection reuse shows up as
/// the number of connections accepted.
class http_test_server {
public:
    struct request {
        std::string method;
        std::string target;
        std::string body;
        uint32_t connection = 0;    ///< 1-based, in accept order
    };

    struct reply {
        unsigned status = 200;
        std::string body = "{}";
        std::vector<std::pair<std::string, std::string>> headers;
        std::chrono::milliseconds delay{0};
        /// Close the socket after replying without announcing it, as a server does to a
        /// keep-alive connection that sat idle too long.
        bool drop_after = false;
        /// Close the socket instead of replying, so the client gets no response at all.
        bool hang_up = false;
        /// Bytes written as the whole response, followed by a close. For responses Beast would
        /// not produce, such as one with no header fields.
        std::string raw;
    };

    using handler = std::function<reply(const request &)>;

    explicit http_test_server(handler on_request = {})
        : handler_(on_request ? std::move(on_request) : [](const request &) { return reply{}; })
        , acceptor_(io_, {boost::asio::ip::address_v4::loopback(), 0})
    {
        boost::asio::co_spawn(io_, accept_loop(), boost::asio::detached);
        thread_ = std::thread([this] { io_.run(); });
    }

    ~http_test_server() {
        io_.stop();
        thread_.join();
    }

    http_test_server(const http_test_server &) = delete;
    http_test_server& operator=(const http_test_server &) = delete;

    std::string base_url() const {
        return "http://127.0.0.1:" + std::to_string(acceptor_.local_endpoint().port());
    }

    uint32_t connections() const { return connections_.load(); }

    std::vector<request> requests() const {
        std::lock_guard lock(mutex_);
        return requests_;
    }

private:
    using tcp = boost::asio::ip::tcp;

    boost::asio::awaitable<void> accept_loop() {
        for (;;) {
            auto accepted = co_await acceptor_.async_accept(
                boost::asio::as_tuple(boost::asio::use_awaitable));
            if (std::get<0>(accepted)) {
                co_return;
            }
            boost::asio::co_spawn(io_, serve(std::move(std::get<1>(accepted)), ++connections_),
                                  boost::asio::detached);
        }
    }

    boost::asio::awaitable<void> serve(tcp::socket socket, uint32_t connection) {
        namespace http = boost::beast::http;
        const auto as_tuple = boost::asio::as_tuple(boost::asio::use_awaitable);

        boost::beast::flat_buffer buffer;
        for (;;) {
            http::request<http::string_body> req;
            const auto read = co_await http::async_read(socket, buffer, req, as_tuple);
            if (std::get<0>(read)) {
                co_return;
            }

            request seen{std::string(req.method_string()), std::string(req.target()), req.body(), connection};
            {
                std::lock_guard lock(mutex_);
                requests_.push_back(seen);
            }

            reply answer = handler_(seen);
            if (!answer.raw.empty()) {
                co_await boost::asio::async_write(socket, boost::asio::buffer(answer.raw), as_tuple);
            }
            if (answer.hang_up || !answer.raw.empty()) {
                boost::system::error_code ignored;
                socket.shutdown(tcp::socket::shutdown_both, ignored);
                socket.close(ignored);
                co_return;
            }
            if (answer.delay.count() > 0) {
                boost::asio::steady_timer timer(socket.get_executor(), answer.delay);
                co_await timer.async_wait(as_tuple);
            }

            http::response<http::string_body> res{static_cast<http::status>(answer.status), 11};
            for (const auto &[name, value] : answer.headers) {
                res.set(name, value);
            }
            res.body() = std::move(answer.body);
            res.keep_alive(req.keep_alive());
            res.prepare_payload();

            const auto written = co_await http::async_write(socket, res, as_tuple);
            if (std::get<0>(written) || answer.drop_after || !req.keep_alive()) {
                boost::system::error_code ignored;
                socket.shutdown(tcp::socket::shutdown_both, ignored);
                socket.close(ignored);
                co_return;
            }
        }
    }

    handler handler_;
    boost::asio::io_context io_;
    tcp::acceptor acceptor_;
    std::thread thread_;
    std::atomic<uint32_t> connections_{0};
    mutable std::mutex mutex_;
    std::vector<request> requests_;
};

}   // namespace alpaca::tests
