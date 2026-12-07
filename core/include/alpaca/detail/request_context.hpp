// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Slick Quant
// https://github.com/SlickQuant/alpaca-cpp

#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

#include <boost/asio/awaitable.hpp>
#include <nlohmann/json.hpp>
#include <slick/net/http.hpp>

#include <alpaca/auth.hpp>
#include <alpaca/rate_limiter.hpp>
#include <alpaca/utils.hpp>

namespace alpaca::detail {

namespace asio = boost::asio;
using json = nlohmann::json;

/// Which authentication scheme a context applies to its requests.
enum class auth_scheme : uint8_t {
    api_key,    ///< APCA-API-KEY-ID / APCA-API-SECRET-KEY (Trading, Market Data)
    basic,      ///< HTTP Basic (Broker API)
};

/// Retry policy applied to transient failures: 429, 5xx, and a GET that got no response.
struct retry_policy {
    uint32_t max_attempts = 3;          ///< total attempts including the first; 1 disables retrying
    uint32_t initial_backoff_ms = 250;  ///< doubled after each failed attempt
    uint32_t max_backoff_ms = 4000;
};

/// Keep-alive connection reuse. A request takes an idle pooled connection, or goes out on a
/// one-off connection when all of them are busy, so no request waits for a connection slot.
/// One-off connections are not capped. Socket I/O and TLS for every client run on slick-net's
/// one I/O thread; JSON parsing stays on the calling thread.
struct connection_policy {
    /// Pooled connections per client, at most 64. 0 opens a new connection for every request.
    uint32_t keep_alive_connections = 8;
    /// A connection idle this long is replaced before its next request, so nothing is sent on one
    /// the server may already have closed (Alpaca closes them after 75 s). 0 never replaces one.
    uint32_t idle_refresh_ms = 60'000;
    /// Deadline for one request: connect, send and the whole response. Must be positive. The
    /// default lets a 64 MiB response through at about 4.5 Mbit/s.
    uint32_t request_timeout_ms = 120'000;
};

class session_pool;

/// The single place every REST call in the SDK passes through.
///
/// It owns base URL joining, authentication headers, client-side rate limiting, retry
/// with exponential backoff, status checking, JSON parsing, and mapping Alpaca's error
/// bodies onto `api_error`. Endpoint methods on the clients are therefore one line each,
/// and the broker library reuses this class rather than reimplementing any of it.
///
/// Copyable: each client owns its own context, and copies share nothing mutable. A copy gets
/// a fresh rate limiter and its own connection pool.
class request_context {
public:
    request_context(std::string base_url,
                    credentials creds,
                    auth_scheme scheme = auth_scheme::api_key,
                    uint32_t requests_per_minute = 200);
    ~request_context();
    request_context(const request_context &other);
    request_context& operator=(const request_context &other);
    request_context(request_context &&other) noexcept;
    request_context& operator=(request_context &&other) noexcept;

    // --- configuration -----------------------------------------------------
    // The setters below are not thread-safe: call them while no other thread is making a
    // request. A coroutine request suspended on this thread keeps the pool it started on.

    std::string_view base_url() const noexcept { return base_url_; }
    /// Also replaces the connection pool. Throws `config_error` when the URL is not
    /// `scheme://host[:port][/path]`, and leaves the context as it was.
    void set_base_url(std::string_view url);

    const credentials& creds() const noexcept { return credentials_; }
    void set_credentials(credentials creds);

    rate_limiter& limiter() noexcept { return limiter_; }
    const rate_limiter& limiter() const noexcept { return limiter_; }

    const retry_policy& retries() const noexcept { return retry_; }
    void set_retry_policy(const retry_policy &policy) noexcept { retry_ = policy; }

    const connection_policy& connections() const noexcept { return connection_; }
    /// Replaces the connection pool; idle connections are closed. Throws `config_error` on a
    /// zero `request_timeout_ms`, and leaves the context as it was.
    void set_connection_policy(const connection_policy &policy);

    // --- synchronous -------------------------------------------------------

    json get(std::string_view path, const query_builder &query = {}) const;

    /// GET returning the response body verbatim, for endpoints that do not answer JSON
    /// (the logos endpoint serves a PNG). Status checking, rate limiting and retry are
    /// applied identically; only the parse step is skipped.
    std::string get_raw(std::string_view path, const query_builder &query = {}) const;

    json post(std::string_view path, const json &body) const;
    json put(std::string_view path, const json &body) const;
    json patch(std::string_view path, const json &body) const;
    json del(std::string_view path, const json &body = json::object()) const;

    // --- coroutine ---------------------------------------------------------

    asio::awaitable<json> async_get(std::string_view path, query_builder query = {}) const;
    asio::awaitable<std::string> async_get_raw(std::string_view path, query_builder query = {}) const;
    asio::awaitable<json> async_post(std::string_view path, json body) const;
    asio::awaitable<json> async_put(std::string_view path, json body) const;
    asio::awaitable<json> async_patch(std::string_view path, json body) const;
    asio::awaitable<json> async_del(std::string_view path, json body = json::object()) const;

    // --- pagination --------------------------------------------------------

    /// Repeatedly GETs `path`, following `next_page_token` until it is null or absent,
    /// invoking `on_page` once per page. The page shape differs per endpoint (an array for
    /// some, an object keyed by symbol for others), so merging is left to the caller.
    void paginate(std::string_view path,
                  query_builder query,
                  const std::function<void(const json &)> &on_page) const;

    asio::awaitable<void> async_paginate(std::string_view path,
                                         query_builder query,
                                         std::function<void(const json &)> on_page) const;

private:
    enum class verb : uint8_t { get, post, put, patch, del };

    /// Sets the base URL and connection policy together: splits the URL into origin and path
    /// prefix and builds a pool for the origin. Throws `config_error` when the two cannot be
    /// used, before anything changes.
    void rebuild(std::string base_url, const connection_policy &policy);

    /// Request target (path prefix, path and query string), sent as is on a pooled connection.
    /// `origin_ + target` is the absolute URL.
    std::string build_target(std::string_view path, const query_builder &query) const;

    /// Headers for one request, including Content-Type for bodied verbs.
    header_list build_headers(bool with_body) const;

    /// Milliseconds to wait before retrying `response`, or -1 when it must not be retried.
    /// Also applies a 429's Retry-After to the limiter.
    int64_t retry_delay_ms(verb v, const slick::net::Http::Response &response, uint32_t attempt,
                           std::string_view target) const;

    /// Logs the failure and throws `api_error`.
    [[noreturn]] void fail(slick::net::Http::Response &response, std::string_view target) const;

    slick::net::Http::Response send(verb v, const std::string &target, const std::string &payload,
                                    bool with_body) const;
    asio::awaitable<slick::net::Http::Response> async_send(verb v, const std::string &target,
                                                           const std::string &payload,
                                                           bool with_body) const;

    /// Runs the rate-limit / send / retry loop and returns the raw body, throwing
    /// `api_error` once the attempts are exhausted or the failure is not retryable.
    std::string execute_raw(verb v, std::string_view path, const query_builder &query,
                            const json *body) const;

    /// `execute_raw` plus JSON parsing.
    json execute(verb v, std::string_view path, const query_builder &query, const json *body) const;

    asio::awaitable<std::string> async_execute_raw(verb v, std::string path, query_builder query,
                                                   std::shared_ptr<const json> body) const;

    asio::awaitable<json> async_execute(verb v, std::string path, query_builder query,
                                        std::shared_ptr<const json> body) const;

    std::string base_url_;
    std::string origin_;        ///< scheme://host[:port]
    std::string prefix_;        ///< path the base URL adds after the origin, e.g. "/proxy"
    credentials credentials_;
    auth_scheme scheme_;
    retry_policy retry_;
    connection_policy connection_;
    mutable rate_limiter limiter_;
    /// Null when keep-alive is off. Shared with each lease, so a coroutine suspended mid-request
    /// keeps its session alive when the pool is replaced.
    std::shared_ptr<session_pool> pool_;
};

/// Parses an Alpaca response body into an `api_error` and throws it.
/// Exposed so the broker library maps errors identically.
[[noreturn]] void throw_api_error(uint32_t status, std::string_view reason, std::string body);

/// Parses a response body, tolerating the empty body returned by 204 responses.
json parse_body(std::string_view body);

}   // namespace alpaca::detail
