// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Slick Quant
// https://github.com/SlickQuant/alpaca-cpp
//
// Offline tests for the REST transport: keep-alive reuse, the busy-pool fallback, idle refresh,
// what is and is not resent when no response arrives, and Retry-After. Everything runs
// against a loopback server.

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <latch>
#include <string>
#include <thread>
#include <vector>

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_future.hpp>

#include <alpaca/detail/request_context.hpp>
#include <alpaca/error.hpp>

#include "http_test_server.hpp"

namespace alpaca::tests {

namespace {

namespace asio = boost::asio;
using namespace std::chrono_literals;
using detail::auth_scheme;
using detail::connection_policy;
using detail::request_context;
using reply = http_test_server::reply;

credentials test_creds() { return credentials("PKTEST", "secret"); }

/// A context with the rate limiter off, so only the connection logic is exercised.
request_context make_context(std::string base_url, connection_policy policy = {}) {
    request_context ctx(std::move(base_url), test_creds(), auth_scheme::api_key, 0);
    ctx.set_connection_policy(policy);
    return ctx;
}

/// Replies normally, then closes the connection without saying so.
reply drop_after_reply(const http_test_server::request &) {
    reply r;
    r.drop_after = true;
    return r;
}

const json order_body{{"symbol", "AAPL"}, {"qty", "1"}};

constexpr auto slow_delay = 400ms;

/// Drives an awaitable to completion on a private io_context and returns its result.
template <typename Awaitable>
auto run_awaitable(Awaitable &&awaitable) {
    asio::io_context io;
    auto future = asio::co_spawn(io, std::forward<Awaitable>(awaitable), asio::use_future);
    io.run();
    return future.get();
}

/// Runs `check(ctx, awaitable)` on every request path: pooled and one-off connections, each
/// with blocking and awaitable calls. Retries are fast so failure paths stay quick.
template <typename Check>
void for_each_path(const http_test_server &server, Check &&check, connection_policy policy = {}) {
    for (const uint32_t pooled : {1u, 0u}) {
        for (const bool awaitable : {false, true}) {
            SCOPED_TRACE(std::string("pooled=") + std::to_string(pooled) +
                         " awaitable=" + (awaitable ? "1" : "0"));
            policy.keep_alive_connections = pooled;
            auto ctx = make_context(server.base_url(), policy);
            ctx.set_retry_policy({.max_attempts = 3, .initial_backoff_ms = 10, .max_backoff_ms = 10});
            check(ctx, awaitable);
        }
    }
}

json post_order(const request_context &ctx, bool awaitable) {
    return awaitable ? run_awaitable(ctx.async_post("/v2/orders", order_body))
                     : ctx.post("/v2/orders", order_body);
}

json get_clock(const request_context &ctx, bool awaitable) {
    return awaitable ? run_awaitable(ctx.async_get("/v2/clock")) : ctx.get("/v2/clock");
}

}   // namespace

TEST(RequestContextKeepAlive, SequentialRequestsShareOneConnection) {
    http_test_server server([](const auto &) {
        reply r;
        r.body = R"({"n":1})";
        return r;
    });
    const auto ctx = make_context(server.base_url());

    for (int i = 0; i < 3; ++i) {
        EXPECT_EQ(ctx.get("/v2/clock")["n"], 1);
    }
    ctx.post("/v2/orders", order_body);

    EXPECT_EQ(server.connections(), 1u);
    const auto seen = server.requests();
    ASSERT_EQ(seen.size(), 4u);
    EXPECT_EQ(seen[3].method, "POST");
    EXPECT_EQ(json::parse(seen[3].body), order_body);
}

TEST(RequestContextKeepAlive, BaseUrlPathPrefixAndQueryReachTheServer) {
    http_test_server server;
    const auto ctx = make_context(server.base_url() + "/proxy/");

    query_builder query;
    query.add("symbols", "AAPL");
    ctx.get("v2/stocks/bars", query);
    ctx.get("/v2/clock");

    const auto seen = server.requests();
    ASSERT_EQ(seen.size(), 2u);
    EXPECT_EQ(seen[0].target, "/proxy/v2/stocks/bars?symbols=AAPL");
    EXPECT_EQ(seen[1].target, "/proxy/v2/clock");
    EXPECT_EQ(server.connections(), 1u);
}

TEST(RequestContextKeepAlive, ZeroConnectionsOpensOnePerRequest) {
    http_test_server server;
    const auto ctx = make_context(server.base_url(), {.keep_alive_connections = 0});

    for (int i = 0; i < 3; ++i) {
        ctx.get("/v2/clock");
    }
    EXPECT_EQ(server.connections(), 3u);
}

// Requests never queue behind a busy connection: the overflow goes out on one-off
// connections, in parallel with the pooled ones.
TEST(RequestContextKeepAlive, BusyPoolSendsTheOverflowOnOneOffConnections) {
    http_test_server server([](const http_test_server::request &req) {
        reply r;
        if (req.target == "/slow") {
            r.delay = slow_delay;
        }
        return r;
    });
    const auto ctx = make_context(server.base_url(), {.keep_alive_connections = 2});

    constexpr int callers = 4;
    std::latch start(callers);
    std::atomic<int> failures{0};
    std::vector<std::thread> threads;
    const auto begin = std::chrono::steady_clock::now();
    for (int i = 0; i < callers; ++i) {
        threads.emplace_back([&] {
            start.arrive_and_wait();
            try {
                ctx.get("/slow");
            }
            catch (...) {
                ++failures;
            }
        });
    }
    for (auto &t : threads) {
        t.join();
    }
    const auto elapsed = std::chrono::steady_clock::now() - begin;

    EXPECT_EQ(failures.load(), 0);
    // Queued two deep behind the pooled connections, they would take two delays.
    EXPECT_LT(elapsed, 2 * slow_delay);
    EXPECT_EQ(server.connections(), static_cast<uint32_t>(callers));

    // The pooled connections stayed open and are reused.
    ctx.get("/fast");
    EXPECT_EQ(server.connections(), static_cast<uint32_t>(callers));
}

// The server closes every connection after replying, as Alpaca does after 75 s idle. Past
// the refresh time the next order goes out on a new connection rather than the dead one.
TEST(RequestContextKeepAlive, IdleConnectionIsReplacedBeforeItsNextRequest) {
    http_test_server server(drop_after_reply);
    const auto ctx = make_context(server.base_url(),
                                  {.keep_alive_connections = 1, .idle_refresh_ms = 100});

    ctx.post("/v2/orders", order_body);
    std::this_thread::sleep_for(250ms);
    EXPECT_NO_THROW(ctx.post("/v2/orders", order_body));

    EXPECT_EQ(server.connections(), 2u);
    EXPECT_EQ(server.requests().size(), 2u);
}

// Without the refresh, an order sent on a connection the server already closed gets no
// response. It may have reached the server, so it must fail rather than go out twice.
TEST(RequestContextKeepAlive, PostWithNoResponseFailsAndIsNotResent) {
    http_test_server server(drop_after_reply);
    const auto ctx = make_context(server.base_url(),
                                  {.keep_alive_connections = 1, .idle_refresh_ms = 0});

    ctx.post("/v2/orders", order_body);
    std::this_thread::sleep_for(100ms);     // let the close reach the client
    try {
        ctx.post("/v2/orders", order_body);
        FAIL() << "an order on a closed connection must fail";
    }
    catch (const api_error &e) {
        EXPECT_TRUE(e.is_no_response());
        EXPECT_FALSE(e.message.empty());
    }
    EXPECT_EQ(server.connections(), 1u);
    EXPECT_EQ(server.requests().size(), 1u);

    // The session reconnects for the next request.
    EXPECT_NO_THROW(ctx.post("/v2/orders", order_body));
    EXPECT_EQ(server.connections(), 2u);
}

// A GET is safe to resend, and the first resend goes out at once.
TEST(RequestContextKeepAlive, GetWithNoResponseIsResentAtOnce) {
    http_test_server server(drop_after_reply);
    auto ctx = make_context(server.base_url(), {.keep_alive_connections = 1, .idle_refresh_ms = 0});
    ctx.set_retry_policy({.max_attempts = 3, .initial_backoff_ms = 2000, .max_backoff_ms = 4000});

    ctx.get("/v2/clock");
    std::this_thread::sleep_for(100ms);
    const auto begin = std::chrono::steady_clock::now();
    EXPECT_NO_THROW(ctx.get("/v2/clock"));
    EXPECT_LT(std::chrono::steady_clock::now() - begin, 1000ms);
    EXPECT_EQ(server.connections(), 2u);

    // Same on the coroutine path.
    std::this_thread::sleep_for(100ms);
    asio::io_context io;
    auto done = asio::co_spawn(io, ctx.async_get("/v2/clock"), asio::use_future);
    io.run();
    EXPECT_NO_THROW(done.get());
    EXPECT_EQ(server.connections(), 3u);
    EXPECT_EQ(server.requests().size(), 3u);
}

// No response is reported as `api_error` status 0 with the reason, and only a GET is resent,
// on every path. Plain `Http`, which one-off requests used before, behaved differently: a
// blocking call made up a 500 that was retried like a real one, so an order could go out
// twice, and a coroutine threw a Boost error.
TEST(RequestContextKeepAlive, NoResponseIsReportedAndOnlyGetIsResent) {
    http_test_server server([](const auto &) {
        reply r;
        r.hang_up = true;
        return r;
    });
    for_each_path(server, [&](const request_context &ctx, bool awaitable) {
        auto before = server.requests().size();
        try {
            post_order(ctx, awaitable);
            ADD_FAILURE() << "expected no response";
        }
        catch (const api_error &e) {
            EXPECT_TRUE(e.is_no_response());
            EXPECT_FALSE(e.message.empty());
        }
        EXPECT_EQ(server.requests().size(), before + 1) << "the order was resent";

        before = server.requests().size();
        EXPECT_THROW(get_clock(ctx, awaitable), api_error);
        EXPECT_EQ(server.requests().size(), before + 3);
    });
}

// Only an explicit transport error means nothing arrived. A response with no header fields
// keeps its status and body, and a 503 is retried as configured, an order included.
TEST(RequestContextKeepAlive, HeaderlessResponseIsStillAResponse) {
    http_test_server server([](const auto &) {
        reply r;
        r.raw = "HTTP/1.1 503 Service Unavailable\r\n\r\nbusy";
        return r;
    });
    for_each_path(server, [&](const request_context &ctx, bool awaitable) {
        const auto before = server.requests().size();
        try {
            post_order(ctx, awaitable);
            ADD_FAILURE() << "expected a 503";
        }
        catch (const api_error &e) {
            EXPECT_EQ(e.http_status, 503u);
            EXPECT_EQ(e.body, "busy");
        }
        EXPECT_EQ(server.requests().size(), before + 3);
    });
}

// An unfiltered asset list is ~15 MB, past Beast's 8 MB default.
TEST(RequestContextKeepAlive, LargeResponsesAreAccepted) {
    const std::string big(12 * 1024 * 1024, 'a');
    http_test_server server([&big](const auto &) {
        reply r;
        r.body = big;
        return r;
    });
    for (const uint32_t pooled : {1u, 0u}) {
        const auto ctx = make_context(server.base_url(), {.keep_alive_connections = pooled});
        EXPECT_EQ(ctx.get_raw("/v2/assets").size(), big.size()) << "pooled=" << pooled;
    }
}

// The policy's timeout reaches pooled and one-off sessions alike. A slow response is no
// response: reported as such, and an order is not resent.
TEST(RequestContextKeepAlive, RequestTimeoutAppliesOnEveryPath) {
    http_test_server server([](const auto &) {
        reply r;
        r.delay = slow_delay;
        return r;
    });
    for_each_path(server, [&](const request_context &ctx, bool awaitable) {
        const auto before = server.requests().size();
        const auto begin = std::chrono::steady_clock::now();
        try {
            post_order(ctx, awaitable);
            ADD_FAILURE() << "expected a timeout";
        }
        catch (const api_error &e) {
            EXPECT_TRUE(e.is_no_response());
            EXPECT_NE(e.message.find("timed out"), std::string::npos) << e.message;
        }
        EXPECT_LT(std::chrono::steady_clock::now() - begin, slow_delay);
        EXPECT_EQ(server.requests().size(), before + 1);
    }, {.request_timeout_ms = 100});
}

// Replacing the pool while a coroutine is suspended mid-request (here from the same io thread)
// must neither close that request's connection nor free the slot it releases afterwards.
TEST(RequestContextKeepAlive, PoolReplacedMidRequestLetsTheRequestFinish) {
    http_test_server server([](const auto &) {
        reply r;
        r.delay = slow_delay;
        r.body = R"({"n":1})";
        return r;
    });
    auto ctx = make_context(server.base_url());
    ctx.set_retry_policy({.max_attempts = 1});

    asio::io_context io;
    auto done = asio::co_spawn(io, ctx.async_get("/v2/clock"), asio::use_future);
    asio::steady_timer timer(io, slow_delay / 4);
    timer.async_wait([&ctx](const auto &) { ctx.set_connection_policy({.keep_alive_connections = 2}); });
    io.run();

    EXPECT_EQ(done.get()["n"], 1);
    EXPECT_EQ(server.requests().size(), 1u);
    EXPECT_EQ(ctx.get("/v2/clock")["n"], 1);
}

// A URL no request could be sent to, or a zero timeout, is refused when set, and the context
// is left as it was.
TEST(RequestContextConfig, UnusableSettingsAreRefusedUpFront) {
    for (const char *url : {"https://paper-api.alpaca.markets/v2?x=1",
                            "https://paper-api.alpaca.markets#top", "https:///v2", ""}) {
        EXPECT_THROW((void)request_context(url, test_creds()), config_error) << url;
    }

    http_test_server server;
    auto ctx = make_context(server.base_url());
    EXPECT_THROW(ctx.set_base_url("https://example.com/?x=1"), config_error);
    EXPECT_EQ(ctx.base_url(), server.base_url());
    EXPECT_THROW(ctx.set_connection_policy({.request_timeout_ms = 0}), config_error);
    EXPECT_EQ(ctx.connections().request_timeout_ms, connection_policy{}.request_timeout_ms);
    EXPECT_THROW(make_context(server.base_url(), {.keep_alive_connections = 0,
                                                  .request_timeout_ms = 0}), config_error);

    EXPECT_NO_THROW(ctx.get("/v2/clock"));
    EXPECT_EQ(server.connections(), 1u);
}

TEST(RequestContextKeepAlive, RetryAfterHoldsTheLimiter) {
    http_test_server server([](const http_test_server::request &req) {
        reply r;
        r.status = 429;
        r.body = R"({"message":"too many requests"})";
        r.headers = {{"Retry-After", req.target == "/long" ? "3600" : "3"}};
        return r;
    });

    request_context ctx(server.base_url(), test_creds(), auth_scheme::api_key, 200);
    ctx.set_retry_policy({.max_attempts = 1});
    EXPECT_THROW(ctx.get("/short"), api_error);
    EXPECT_GT(ctx.limiter().wait_time_ns(), 2'000'000'000ull);
    EXPECT_LE(ctx.limiter().wait_time_ns(), 3'000'000'000ull);

    // Clamped to a minute, Alpaca's metering window.
    request_context clamped(server.base_url(), test_creds(), auth_scheme::api_key, 200);
    clamped.set_retry_policy({.max_attempts = 1});
    EXPECT_THROW(clamped.get("/long"), api_error);
    EXPECT_GT(clamped.limiter().wait_time_ns(), 59'000'000'000ull);
    EXPECT_LE(clamped.limiter().wait_time_ns(), 60'000'000'000ull);
}

TEST(RequestContextKeepAlive, CopiesKeepTheirOwnConnections) {
    http_test_server server;
    const auto original = make_context(server.base_url());
    const request_context copy = original;

    original.get("/a");
    copy.get("/b");
    original.get("/c");
    copy.get("/d");
    EXPECT_EQ(server.connections(), 2u);
}

TEST(RequestContextKeepAlive, AwaitableRequestsShareOneConnection) {
    http_test_server server;
    const auto ctx = make_context(server.base_url());

    asio::io_context io;
    auto done = asio::co_spawn(io, [&ctx]() -> asio::awaitable<void> {
        for (int i = 0; i < 3; ++i) {
            co_await ctx.async_get("/v2/clock");
        }
        co_await ctx.async_post("/v2/orders", order_body);
    }, asio::use_future);
    io.run();
    done.get();

    EXPECT_EQ(server.connections(), 1u);
    EXPECT_EQ(server.requests().size(), 4u);
}

}   // namespace alpaca::tests
