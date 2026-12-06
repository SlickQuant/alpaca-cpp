// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Slick Quant
// https://github.com/SlickQuant/alpaca-cpp

#pragma once

#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <alpaca/environment.hpp>

namespace alpaca {

using header_list = std::vector<std::pair<std::string, std::string>>;

/// Environment variable names `credentials::from_env` reads. The defaults are the names the
/// official SDKs use; override any of them to read your own, e.g. `{"MY_KEY", "MY_SECRET"}`.
/// An empty name is never read, so `.oauth_token = ""` skips the token lookup.
///
/// An empty braced list binds to the `environment` overload, so `from_env({})` means paper
/// with fallback. `from_env()` is the one that uses these defaults.
struct env_var_names {
    std::string_view key_id = "APCA_API_KEY_ID";
    std::string_view secret_key = "APCA_API_SECRET_KEY";
    std::string_view oauth_token = "APCA_API_OAUTH_TOKEN";
};

/// The pair `from_env(environment::paper)` tries before falling back to `env_var_names{}`.
inline constexpr env_var_names paper_env_var_names{
    "APCA_PAPER_API_KEY_ID", "APCA_PAPER_API_SECRET_KEY", "APCA_PAPER_API_OAUTH_TOKEN"};

/// Alpaca API credentials.
///
/// Alpaca accepts three authentication schemes and the right one depends on the API:
///   * Trading and Market Data — `APCA-API-KEY-ID` / `APCA-API-SECRET-KEY` headers
///   * Broker API             — HTTP Basic with the key/secret pair
///   * OAuth (either)         — `Authorization: Bearer <token>`
///
/// All three live here so the broker library needs no authentication code of its own.
struct credentials {
    std::string api_key_id;
    std::string api_secret_key;
    /// When set, takes precedence over the key/secret pair.
    std::string oauth_token;

    credentials() = default;

    credentials(std::string key_id, std::string secret_key)
        : api_key_id(std::move(key_id))
        , api_secret_key(std::move(secret_key))
    {}

    /// Builds credentials from `APCA_API_KEY_ID` / `APCA_API_SECRET_KEY`, falling back to
    /// `APCA_API_OAUTH_TOKEN`. These are the same names the official SDKs use.
    static credentials from_env();

    /// Builds credentials from the named variables. A named variable that is unset stays empty;
    /// there is no per-name `APCA_*` fallback. Fields left out of `names` keep their defaults, so
    /// `from_env({"MY_KEY", "MY_SECRET"})` still reads `APCA_API_OAUTH_TOKEN`, and a token
    /// there wins over the keys; pass `.oauth_token = ""` to skip it. An empty result handed
    /// to a client is resolved from the default names (see `resolve`), so check `empty()`.
    static credentials from_env(const env_var_names &names);

    /// Environment-aware variant, using the default names.
    ///
    /// Paper and live keys are not interchangeable — a live key (`AK...`) is rejected by
    /// `paper-api.alpaca.markets` with HTTP 401 — so keeping both in the environment at
    /// once needs two variable pairs. For `environment::paper` this reads
    /// `paper_env_var_names` and falls back to `env_var_names{}` when none of the paper
    /// variables is set. Live and sandbox always read `env_var_names{}`.
    static credentials from_env(environment env);

    /// Returns `creds` unchanged when it carries anything, otherwise resolves it from the
    /// environment for `env`. This is what the clients apply to a default-constructed
    /// credentials argument.
    static credentials resolve(credentials creds, environment env) {
        return creds.empty() ? from_env(env) : std::move(creds);
    }

    /// Builds OAuth credentials from a bearer token.
    static credentials from_oauth_token(std::string token) {
        credentials c;
        c.oauth_token = std::move(token);
        return c;
    }

    bool empty() const noexcept {
        return oauth_token.empty() && (api_key_id.empty() || api_secret_key.empty());
    }

    bool uses_oauth() const noexcept { return !oauth_token.empty(); }

    /// Headers for the Trading and Market Data APIs.
    header_list trading_headers() const;

    /// Headers for the Broker API (HTTP Basic).
    header_list basic_auth_headers() const;

    /// Websocket auth payload for the market data streams and the trade-updates stream.
    /// OAuth uses the documented `{"key":"oauth","secret":"<token>"}` form.
    std::string stream_auth_message(std::string_view action = "auth") const;
};

/// Base64-encodes arbitrary bytes (used for Broker API HTTP Basic auth).
std::string base64_encode(std::string_view data);

}   // namespace alpaca
