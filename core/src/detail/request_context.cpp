// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Slick Quant
// https://github.com/SlickQuant/alpaca-cpp

#include <alpaca/detail/request_context.hpp>
#include <alpaca/error.hpp>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cctype>
#include <charconv>
#include <chrono>
#include <thread>
#include <utility>

#include <boost/asio/steady_timer.hpp>
#include <boost/asio/this_coro.hpp>
#include <boost/asio/use_awaitable.hpp>

#include <slick/net/http.hpp>
#include <slick/net/http_session.hpp>
#include <slick/net/logging.hpp>

using Http = slick::net::Http;
using HttpSession = slick::net::HttpSession;

namespace alpaca::detail {

namespace {

/// Largest response accepted. An unfiltered asset list is ~15 MB, past Beast's 8 MB default.
constexpr std::size_t max_response_bytes = 64 * 1024 * 1024;

/// The pool's busy mask is one 64-bit word.
constexpr uint32_t max_pool_size = 64;

/// Alpaca meters per minute, so a longer Retry-After is never meaningful.
constexpr uint32_t max_retry_after_seconds = 60;

/// Indexed by `request_context::verb`.
constexpr std::string_view verb_names[] = {"GET", "POST", "PUT", "PATCH", "DELETE"};

uint64_t steady_now_ns() noexcept {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

/// Trims the trailing slash so joining a path never produces a double slash.
std::string normalize_base_url(std::string_view url) {
    std::string out(url);
    while (!out.empty() && out.back() == '/') {
        out.pop_back();
    }
    return out;
}

/// Splits `scheme://host[:port][/prefix]` into origin and path prefix. False when there is no
/// host, or a query or fragment that cannot sit in front of a request path.
bool split_origin(std::string_view url, std::string &origin, std::string &prefix) {
    if (url.find_first_of("?#") != std::string_view::npos) {
        return false;
    }
    const size_t scheme_end = url.find("://");
    const size_t host_begin = scheme_end == std::string_view::npos ? 0 : scheme_end + 3;
    const size_t host_end = std::min(url.find('/', host_begin), url.size());
    if (host_end == host_begin) {
        return false;
    }
    origin.assign(url.substr(0, host_end));
    prefix.assign(url.substr(host_end));
    return true;
}

bool is_blank(std::string_view s) noexcept {
    return std::all_of(s.begin(), s.end(), [](unsigned char c) { return std::isspace(c) != 0; });
}

/// Alpaca signals a retryable condition with 429 or any 5xx.
bool is_retryable_status(uint32_t status) noexcept {
    return status == 429 || (status >= 500 && status < 600);
}

uint32_t next_backoff_ms(const retry_policy &policy, uint32_t attempt) noexcept {
    uint64_t backoff = policy.initial_backoff_ms;
    for (uint32_t i = 1; i < attempt; ++i) {
        backoff *= 2;
        if (backoff >= policy.max_backoff_ms) {
            return policy.max_backoff_ms;
        }
    }
    return static_cast<uint32_t>(std::min<uint64_t>(backoff, policy.max_backoff_ms));
}

/// Seconds a 429's Retry-After asks for, clamped to [1, 60]. 1 when the header is absent or
/// in its HTTP-date form.
uint32_t retry_after_seconds(const header_list &headers) noexcept {
    constexpr std::string_view name = "retry-after";
    for (const auto &[key, value] : headers) {
        const bool match = std::equal(key.begin(), key.end(), name.begin(), name.end(),
            [](char a, char b) { return std::tolower(static_cast<unsigned char>(a)) == b; });
        if (!match) {
            continue;
        }
        uint32_t seconds = 0;
        const auto [end, ec] = std::from_chars(value.data(), value.data() + value.size(), seconds);
        if (ec == std::errc::result_out_of_range) {
            return max_retry_after_seconds;
        }
        if (ec != std::errc{}) {
            return 1;
        }
        return std::clamp<uint32_t>(seconds, 1, max_retry_after_seconds);
    }
    return 1;
}

/// HttpSession sets `transport_error` (leaving the status 0) exactly when no response arrived.
/// Every request goes through one, so this is the only test: a response without header fields
/// is still a response.
bool got_no_response(const Http::Response &response) noexcept {
    return !response.transport_error.empty();
}

/// The response for a request that never went out.
Http::Response not_sent(std::string why) {
    Http::Response response;
    response.transport_error = std::move(why);
    return response;
}

/// A session to `origin`, pooled or single-use, taking responses up to `max_response_bytes`.
/// Null with `refused` set when HttpSession turns the origin or timeout down.
std::unique_ptr<HttpSession> try_open_session(const std::string &origin, uint32_t timeout_ms,
                                              std::string &refused) {
    try {
        HttpSession::Options options;
        options.timeout = std::chrono::milliseconds(timeout_ms);
        options.body_limit = max_response_bytes;
        return std::make_unique<HttpSession>(origin, std::move(options));
    }
    catch (const std::exception &e) {
        refused = e.what();
        return nullptr;
    }
}

/// `try_open_session`, throwing `config_error` on refusal.
std::unique_ptr<HttpSession> open_session(const std::string &origin, uint32_t timeout_ms) {
    std::string refused;
    auto session = try_open_session(origin, timeout_ms, refused);
    if (!session) {
        throw config_error("alpaca cannot send requests to " + origin + ": " + refused);
    }
    return session;
}

}   // namespace

/// Keep-alive sessions to one origin. A request claims an idle one by setting its bit in one
/// atomic mask (a CAS, no lock) and has the slot to itself until the lease releases it.
class session_pool {
public:
    /// Throws `config_error` when HttpSession refuses the origin or timeout.
    session_pool(const std::string &origin, const connection_policy &policy)
        : origin_(origin)
        , idle_refresh_ns_(static_cast<uint64_t>(policy.idle_refresh_ms) * 1'000'000ull)
        , timeout_ms_(policy.request_timeout_ms)
        , size_(std::min(policy.keep_alive_connections, max_pool_size))
        , all_mask_(size_ == 64 ? ~0ull : (1ull << size_) - 1)
        , slots_(std::make_unique<slot[]>(size_))
    {
        // Built now rather than on first use: the first session starts slick-net's I/O
        // runtime, a function-local static. Starting it inside this constructor makes it
        // outlive the owning client even when that client is a static itself.
        for (uint32_t i = 0; i < size_; ++i) {
            slots_[i].session = open_session(origin_, timeout_ms_);
        }
    }

    session_pool(const session_pool &) = delete;
    session_pool& operator=(const session_pool &) = delete;

    /// Holds a claimed slot, and the pool with it, until destroyed.
    class lease {
    public:
        lease() noexcept = default;
        lease(std::shared_ptr<session_pool> pool, uint32_t index) noexcept
            : pool_(std::move(pool)), index_(index) {}
        lease(lease &&other) noexcept = default;
        lease& operator=(lease &&) = delete;
        ~lease() {
            if (pool_) {
                pool_->release(index_);
            }
        }

        explicit operator bool() const noexcept { return pool_ != nullptr; }
        HttpSession& session() const noexcept { return *pool_->slots_[index_].session; }

    private:
        std::shared_ptr<session_pool> pool_;
        uint32_t index_ = 0;
    };

    /// An idle session of `pool`, or an empty lease when every one is busy.
    static lease try_acquire(const std::shared_ptr<session_pool> &pool) {
        session_pool &p = *pool;
        uint64_t busy = p.busy_.load(std::memory_order_relaxed);
        for (;;) {
            const uint64_t idle = ~busy & p.all_mask_;
            if (idle == 0) {
                return {};
            }
            // Lowest first: slot 0 takes most of the traffic, so it is the likeliest to be warm.
            const uint64_t bit = idle & (~idle + 1);
            if (p.busy_.compare_exchange_weak(busy, busy | bit, std::memory_order_acquire,
                                              std::memory_order_relaxed)) {
                const auto index = static_cast<uint32_t>(std::countr_zero(bit));
                lease claimed(pool, index);
                p.refresh_if_idle(p.slots_[index]);
                return claimed;
            }
        }
    }

private:
    struct slot {
        std::unique_ptr<HttpSession> session;
        uint64_t last_used_ns = 0;      ///< 0 until a request on this session returns
    };

    /// Replaces a session idle past the refresh time. The server may have closed its connection
    /// without the session noticing, and a request sent on it would fail with nothing to say
    /// whether it got through. If a new session is refused, the old one stays: it reconnects
    /// after a failure, and only a GET is resent.
    void refresh_if_idle(slot &s) {
        if (idle_refresh_ns_ == 0 || s.last_used_ns == 0 ||
            steady_now_ns() - s.last_used_ns < idle_refresh_ns_) {
            return;
        }
        std::string refused;
        if (auto fresh = try_open_session(origin_, timeout_ms_, refused)) {
            s.session = std::move(fresh);   // the old one closes its connection on destruction
            s.last_used_ns = 0;
        }
        else {
            LOG_WARN("alpaca kept an idle connection to {}: {}", origin_, refused);
        }
    }

    void release(uint32_t index) noexcept {
        slots_[index].last_used_ns = steady_now_ns();
        busy_.fetch_and(~(1ull << index), std::memory_order_release);
    }

    std::string origin_;
    uint64_t idle_refresh_ns_;
    uint32_t timeout_ms_;
    uint32_t size_;
    uint64_t all_mask_;
    std::unique_ptr<slot[]> slots_;
    std::atomic<uint64_t> busy_{0};
};

json parse_body(std::string_view body) {
    // 204 No Content and some DELETE responses come back with an empty body.
    if (body.empty() || is_blank(body)) {
        return json();
    }
    try {
        return json::parse(body);
    }
    catch (const std::exception &e) {
        throw parse_error(e.what(), std::string(body));
    }
}

void throw_api_error(uint32_t status, std::string_view reason, std::string body) {
    int32_t code = 0;
    std::string message;

    // Alpaca error bodies are {"code": 40010001, "message": "..."}; some endpoints send
    // only a message, and a few send plain text. Fall back gracefully through all three.
    try {
        if (!body.empty() && !is_blank(body)) {
            const auto j = json::parse(body);
            if (j.is_object()) {
                if (j.contains("code") && j["code"].is_number()) {
                    code = j["code"].get<int32_t>();
                }
                if (j.contains("message") && j["message"].is_string()) {
                    message = j["message"].get<std::string>();
                }
                else if (j.contains("error") && j["error"].is_string()) {
                    message = j["error"].get<std::string>();
                }
            }
        }
    }
    catch (const std::exception &) {
        // Body was not JSON; the raw text is preserved on the exception.
    }

    if (message.empty()) {
        message = reason.empty() ? body : std::string(reason);
    }

    throw api_error(status, code, std::move(message), std::move(body));
}

request_context::request_context(std::string base_url,
                                 credentials creds,
                                 auth_scheme scheme,
                                 uint32_t requests_per_minute)
    : credentials_(std::move(creds))
    , scheme_(scheme)
    , limiter_(requests_per_minute)
{
    rebuild(normalize_base_url(base_url), connection_);
}

request_context::~request_context() = default;

request_context::request_context(const request_context &other)
    : credentials_(other.credentials_)
    , scheme_(other.scheme_)
    , retry_(other.retry_)
    , limiter_(other.limiter_)
{
    rebuild(other.base_url_, other.connection_);
}

request_context& request_context::operator=(const request_context &other) {
    if (this != &other) {
        rebuild(other.base_url_, other.connection_);
        credentials_ = other.credentials_;
        scheme_ = other.scheme_;
        retry_ = other.retry_;
        limiter_ = other.limiter_;
    }
    return *this;
}

request_context::request_context(request_context &&other) noexcept = default;
request_context& request_context::operator=(request_context &&other) noexcept = default;

void request_context::set_base_url(std::string_view url) {
    rebuild(normalize_base_url(url), connection_);
}

void request_context::set_credentials(credentials creds) {
    credentials_ = std::move(creds);
}

void request_context::set_connection_policy(const connection_policy &policy) {
    rebuild(base_url_, policy);
}

void request_context::rebuild(std::string base_url, const connection_policy &policy) {
    std::string origin;
    std::string prefix;
    if (!split_origin(base_url, origin, prefix)) {
        throw config_error("alpaca base URL must be scheme://host[:port][/path] with no query or "
                           "fragment: '" + base_url + "'");
    }
    if (policy.request_timeout_ms == 0) {
        throw config_error("alpaca connection_policy::request_timeout_ms must be positive");
    }
    // With keep-alive off, one throwaway session still lets HttpSession refuse the origin
    // here, once, rather than on every request.
    std::shared_ptr<session_pool> pool;
    if (policy.keep_alive_connections == 0) {
        open_session(origin, policy.request_timeout_ms);
    }
    else {
        pool = std::make_shared<session_pool>(origin, policy);
    }

    base_url_ = std::move(base_url);
    origin_ = std::move(origin);
    prefix_ = std::move(prefix);
    connection_ = policy;
    pool_ = std::move(pool);
}

std::string request_context::build_target(std::string_view path, const query_builder &query) const {
    std::string target;
    target.reserve(prefix_.size() + path.size() + 64);
    target += prefix_;
    if (path.empty() || path.front() != '/') {
        target.push_back('/');
    }
    target += path;
    target += query.str();
    return target;
}

header_list request_context::build_headers(bool with_body) const {
    header_list headers = (scheme_ == auth_scheme::basic)
        ? credentials_.basic_auth_headers()
        : credentials_.trading_headers();

    headers.emplace_back("Accept", "application/json");
    if (with_body) {
        headers.emplace_back("Content-Type", "application/json");
    }
    return headers;
}

int64_t request_context::retry_delay_ms(verb v, const Http::Response &response, uint32_t attempt,
                                        std::string_view target) const {
    const bool no_response = got_no_response(response);
    if (response.result_code == 429) {
        limiter_.notify_rate_limited(retry_after_seconds(response.headers));
    }

    // A GET is safe to send again. Anything else that got no response may still have reached
    // Alpaca (an order, say), so it is never resent.
    const bool retryable = no_response ? v == verb::get : is_retryable_status(response.result_code);
    if (!retryable || attempt >= retry_.max_attempts) {
        return -1;
    }

    // No response usually means a dropped connection, so the first retry goes out at once.
    const uint32_t backoff = (no_response && attempt == 1) ? 0 : next_backoff_ms(retry_, attempt);
    if (no_response) {
        LOG_WARN("alpaca request {}{} got no response: {} (attempt {}/{}), retrying in {}ms",
                 origin_, target, response.transport_error, attempt, retry_.max_attempts, backoff);
    }
    else {
        LOG_WARN("alpaca request {}{} failed with {} (attempt {}/{}), retrying in {}ms",
                 origin_, target, response.result_code, attempt, retry_.max_attempts, backoff);
    }
    return backoff;
}

void request_context::fail(Http::Response &response, std::string_view target) const {
    if (got_no_response(response)) {
        LOG_ERROR("alpaca request {}{} got no response: {}", origin_, target, response.transport_error);
        throw_api_error(api_error::no_response, response.transport_error, {});
    }
    LOG_ERROR("alpaca request {}{} failed with {}: {}", origin_, target, response.result_code,
              response.result_text);
    throw_api_error(response.result_code, response.reason, std::move(response.result_text));
}

Http::Response request_context::send(verb v, const std::string &target, const std::string &payload,
                                     bool with_body) const {
    std::string method(verb_names[static_cast<size_t>(v)]);
    header_list headers = build_headers(with_body);
    if (pool_) {
        if (auto lease = session_pool::try_acquire(pool_)) {
            return lease.session().request(std::move(method), target, payload, std::move(headers));
        }
    }

    // Keep-alive is off or every pooled connection is busy: a session used for this request
    // only, so a failure is reported exactly as on a pooled one.
    std::string refused;
    const auto session = try_open_session(origin_, connection_.request_timeout_ms, refused);
    if (!session) {
        return not_sent(std::move(refused));
    }
    return session->request(std::move(method), target, payload, std::move(headers));
}

asio::awaitable<Http::Response> request_context::async_send(verb v, const std::string &target,
                                                            const std::string &payload,
                                                            bool with_body) const {
    std::string method(verb_names[static_cast<size_t>(v)]);
    header_list headers = build_headers(with_body);
    if (pool_) {
        // The lease holds the pool across the suspension, so replacing pool_ meanwhile is safe.
        if (auto lease = session_pool::try_acquire(pool_)) {
            co_return co_await lease.session().co_request(std::move(method), target, payload,
                                                          std::move(headers));
        }
    }

    std::string refused;
    const auto session = try_open_session(origin_, connection_.request_timeout_ms, refused);
    if (!session) {
        co_return not_sent(std::move(refused));
    }
    co_return co_await session->co_request(std::move(method), target, payload, std::move(headers));
}

std::string request_context::execute_raw(verb v, std::string_view path,
                                         const query_builder &query, const json *body) const {
    const std::string target = build_target(path, query);
    const std::string payload = body ? body->dump() : std::string{};
    const bool with_body = v == verb::del ? body != nullptr : v != verb::get;

    for (uint32_t attempt = 1;; ++attempt) {
        limiter_.acquire();

        Http::Response response = send(v, target, payload, with_body);
        if (response.is_ok()) {
            return std::move(response.result_text);
        }

        const int64_t delay = retry_delay_ms(v, response, attempt, target);
        if (delay < 0) {
            fail(response, target);
        }
        if (delay > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(delay));
        }
    }
}

json request_context::execute(verb v, std::string_view path,
                              const query_builder &query, const json *body) const {
    return parse_body(execute_raw(v, path, query, body));
}

json request_context::get(std::string_view path, const query_builder &query) const {
    return execute(verb::get, path, query, nullptr);
}

std::string request_context::get_raw(std::string_view path, const query_builder &query) const {
    return execute_raw(verb::get, path, query, nullptr);
}

json request_context::post(std::string_view path, const json &body) const {
    return execute(verb::post, path, {}, &body);
}

json request_context::put(std::string_view path, const json &body) const {
    return execute(verb::put, path, {}, &body);
}

json request_context::patch(std::string_view path, const json &body) const {
    return execute(verb::patch, path, {}, &body);
}

json request_context::del(std::string_view path, const json &body) const {
    return execute(verb::del, path, {}, body.empty() ? nullptr : &body);
}

asio::awaitable<std::string> request_context::async_execute_raw(
        verb v, std::string path, query_builder query, std::shared_ptr<const json> body) const {
    const std::string target = build_target(path, query);
    const std::string payload = body ? body->dump() : std::string{};
    const bool with_body = v == verb::del ? body != nullptr : v != verb::get;

    for (uint32_t attempt = 1;; ++attempt) {
        // The limiter can only be waited on without blocking the io_context by polling it
        // through a timer, so honour the reservation asynchronously.
        while (!limiter_.try_acquire()) {
            const uint64_t wait_ns = std::max<uint64_t>(limiter_.wait_time_ns(), 1'000'000ull);
            asio::steady_timer timer(co_await asio::this_coro::executor);
            timer.expires_after(std::chrono::nanoseconds(wait_ns));
            co_await timer.async_wait(asio::use_awaitable);
        }

        Http::Response response = co_await async_send(v, target, payload, with_body);
        if (response.is_ok()) {
            co_return std::move(response.result_text);
        }

        const int64_t delay = retry_delay_ms(v, response, attempt, target);
        if (delay < 0) {
            fail(response, target);
        }
        if (delay > 0) {
            asio::steady_timer timer(co_await asio::this_coro::executor);
            timer.expires_after(std::chrono::milliseconds(delay));
            co_await timer.async_wait(asio::use_awaitable);
        }
    }
}

asio::awaitable<json> request_context::async_execute(verb v, std::string path, query_builder query,
                                                     std::shared_ptr<const json> body) const {
    co_return parse_body(co_await async_execute_raw(v, std::move(path), std::move(query),
                                                    std::move(body)));
}

asio::awaitable<json> request_context::async_get(std::string_view path, query_builder query) const {
    return async_execute(verb::get, std::string(path), std::move(query), nullptr);
}

asio::awaitable<std::string> request_context::async_get_raw(std::string_view path,
                                                            query_builder query) const {
    return async_execute_raw(verb::get, std::string(path), std::move(query), nullptr);
}

asio::awaitable<json> request_context::async_post(std::string_view path, json body) const {
    return async_execute(verb::post, std::string(path), {}, std::make_shared<const json>(std::move(body)));
}

asio::awaitable<json> request_context::async_put(std::string_view path, json body) const {
    return async_execute(verb::put, std::string(path), {}, std::make_shared<const json>(std::move(body)));
}

asio::awaitable<json> request_context::async_patch(std::string_view path, json body) const {
    return async_execute(verb::patch, std::string(path), {}, std::make_shared<const json>(std::move(body)));
}

asio::awaitable<json> request_context::async_del(std::string_view path, json body) const {
    auto payload = body.empty() ? nullptr : std::make_shared<const json>(std::move(body));
    return async_execute(verb::del, std::string(path), {}, std::move(payload));
}

void request_context::paginate(std::string_view path,
                               query_builder query,
                               const std::function<void(const json &)> &on_page) const {
    for (;;) {
        const json page = get(path, query);
        on_page(page);

        if (!page.is_object() || !page.contains("next_page_token") || page["next_page_token"].is_null()) {
            return;
        }
        const auto token = page["next_page_token"].get<std::string>();
        if (token.empty()) {
            return;
        }
        query.set("page_token", token);
    }
}

asio::awaitable<void> request_context::async_paginate(std::string_view path,
                                                      query_builder query,
                                                      std::function<void(const json &)> on_page) const {
    const std::string target(path);
    for (;;) {
        const json page = co_await async_get(target, query);
        on_page(page);

        if (!page.is_object() || !page.contains("next_page_token") || page["next_page_token"].is_null()) {
            co_return;
        }
        const auto token = page["next_page_token"].get<std::string>();
        if (token.empty()) {
            co_return;
        }
        query.set("page_token", token);
    }
}

}   // namespace alpaca::detail
