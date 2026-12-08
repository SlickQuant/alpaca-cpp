// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Slick Quant
// https://github.com/SlickQuant/alpaca-cpp

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include <alpaca/common.hpp>
#include <alpaca/utils.hpp>

namespace alpaca {

using json = nlohmann::json;

/// One trading session. `GET /v2/calendar`.
///
/// Alpaca reports `open`/`close` as bare `HH:MM` strings in US/Eastern, so both the raw
/// string and a nanoseconds-since-midnight form are kept — the string is what round-trips
/// back into a request, the integer is what arithmetic wants. `session_open`/`session_close`
/// bound the extended-hours window (pre-market to after-hours) and arrive as compact `HHMM`.
/// The overnight session is only reported by the v3 calendar; see `market_calendar_day`.
struct calendar_day {
    // Members are only ever appended: callers aggregate-initialize this positionally.
    std::string date;               ///< YYYY-MM-DD
    std::string open;               ///< HH:MM, US/Eastern
    std::string close;              ///< HH:MM, US/Eastern
    std::string settlement_date;    ///< YYYY-MM-DD
    uint64_t date_ns = 0;           ///< `date` as nanoseconds since the Unix epoch (UTC midnight)
    uint64_t open_ns = 0;           ///< `open` as nanoseconds since midnight
    uint64_t close_ns = 0;          ///< `close` as nanoseconds since midnight
    std::string session_open;       ///< HHMM, US/Eastern, e.g. "0400"
    std::string session_close;      ///< HHMM, US/Eastern, e.g. "2000"
    uint64_t session_open_ns = 0;   ///< `session_open` as nanoseconds since midnight
    uint64_t session_close_ns = 0;  ///< `session_close` as nanoseconds since midnight
};

inline void from_json(const json &j, calendar_day &c) {
    VARIABLE_FROM_JSON(j, c, date);
    VARIABLE_FROM_JSON(j, c, open);
    VARIABLE_FROM_JSON(j, c, close);
    VARIABLE_FROM_JSON(j, c, session_open);
    VARIABLE_FROM_JSON(j, c, session_close);
    VARIABLE_FROM_JSON(j, c, settlement_date);
    c.date_ns = date_to_nanoseconds(c.date);
    c.open_ns = time_of_day_to_nanoseconds(c.open);
    c.close_ns = time_of_day_to_nanoseconds(c.close);
    c.session_open_ns = time_of_day_to_nanoseconds(c.session_open);
    c.session_close_ns = time_of_day_to_nanoseconds(c.session_close);
}

/// Writes the raw strings, which are what Alpaca sends; the `_ns` fields are derived from them.
inline void to_json(json &j, const calendar_day &c) {
    j = json::object();
    VARIABLE_TO_JSON(j, c, date);
    VARIABLE_TO_JSON(j, c, open);
    VARIABLE_TO_JSON(j, c, close);
    VARIABLE_TO_JSON(j, c, session_open);
    VARIABLE_TO_JSON(j, c, session_close);
    VARIABLE_TO_JSON(j, c, settlement_date);
}

/// Query parameters for `GET /v2/calendar`.
struct calendar_query {
    std::optional<std::string> start;       ///< YYYY-MM-DD
    std::optional<std::string> end;         ///< YYYY-MM-DD
    std::optional<std::string> date_type;   ///< "TRADING" or "SETTLEMENT"

    query_builder build() const {
        query_builder q;
        q.add("start", start);
        q.add("end", end);
        q.add("date_type", date_type);
        return q;
    }
};

/// Current market state. `GET /v2/clock`. `is_open` covers regular hours only; use
/// `get_market_clocks` (v3) to tell pre-market, after-hours and overnight apart.
struct market_clock {
    uint64_t timestamp = 0;     ///< nanoseconds since the Unix epoch
    uint64_t next_open = 0;
    uint64_t next_close = 0;
    bool is_open = false;
};

inline void from_json(const json &j, market_clock &c) {
    TIMESTAMP_FROM_JSON(j, c, timestamp);
    TIMESTAMP_FROM_JSON(j, c, next_open);
    TIMESTAMP_FROM_JSON(j, c, next_close);
    BOOL_FROM_JSON(j, c, is_open);
}

inline void to_json(json &j, const market_clock &c) {
    j = json::object();
    TIMESTAMP_TO_JSON(j, c, timestamp);
    TIMESTAMP_TO_JSON(j, c, next_open);
    TIMESTAMP_TO_JSON(j, c, next_close);
    VARIABLE_TO_JSON(j, c, is_open);
}

// ---------------------------------------------------------------------------
// v3 calendar and clock
//
// Per-market and session-aware, and the only place the overnight session shows up. Every
// session bound is nanoseconds since the Unix epoch, 0 when the market has no such session
// that day (US markets have no lunch).
// ---------------------------------------------------------------------------

/// Market identity in the v3 calendar and clock responses.
struct market_info {
    std::string acronym;    ///< e.g. "NYSE", "BOATS"
    std::string bic;
    std::string mic;        ///< ISO 10383, e.g. "XNYS"
    std::string name;
    std::string timezone;   ///< IANA, e.g. "America/New_York"
};

inline void from_json(const json &j, market_info &m) {
    VARIABLE_FROM_JSON(j, m, acronym);
    VARIABLE_FROM_JSON(j, m, bic);
    VARIABLE_FROM_JSON(j, m, mic);
    VARIABLE_FROM_JSON(j, m, name);
    VARIABLE_FROM_JSON(j, m, timezone);
}

/// One trading day. `GET /v3/calendar/{market}`.
struct market_calendar_day {
    std::string date;               ///< YYYY-MM-DD, the trade date
    std::string settlement_date;    ///< YYYY-MM-DD
    uint64_t date_ns = 0;           ///< `date` as nanoseconds since the Unix epoch (UTC midnight)
    uint64_t overnight_start = 0;   ///< falls on the previous calendar day
    uint64_t overnight_end = 0;
    uint64_t pre_start = 0;
    uint64_t pre_end = 0;
    uint64_t core_start = 0;        ///< regular hours
    uint64_t core_end = 0;
    uint64_t lunch_start = 0;
    uint64_t lunch_end = 0;
    uint64_t post_start = 0;
    uint64_t post_end = 0;
};

inline void from_json(const json &j, market_calendar_day &c) {
    VARIABLE_FROM_JSON(j, c, date);
    VARIABLE_FROM_JSON(j, c, settlement_date);
    c.date_ns = date_to_nanoseconds(c.date);
    TIMESTAMP_FROM_JSON(j, c, overnight_start);
    TIMESTAMP_FROM_JSON(j, c, overnight_end);
    TIMESTAMP_FROM_JSON(j, c, pre_start);
    TIMESTAMP_FROM_JSON(j, c, pre_end);
    TIMESTAMP_FROM_JSON(j, c, core_start);
    TIMESTAMP_FROM_JSON(j, c, core_end);
    TIMESTAMP_FROM_JSON(j, c, lunch_start);
    TIMESTAMP_FROM_JSON(j, c, lunch_end);
    TIMESTAMP_FROM_JSON(j, c, post_start);
    TIMESTAMP_FROM_JSON(j, c, post_end);
}

/// `GET /v3/calendar/{market}` response.
struct market_calendar {
    market_info market;
    std::vector<market_calendar_day> calendar;
};

inline void from_json(const json &j, market_calendar &c) {
    STRUCT_FROM_JSON(j, c, market);
    VARIABLE_FROM_JSON(j, c, calendar);
}

/// Query parameters for `GET /v3/calendar/{market}`. Alpaca defaults to today through a
/// week out, in the market's own timezone.
struct market_calendar_query {
    std::optional<std::string> start;       ///< YYYY-MM-DD
    std::optional<std::string> end;         ///< YYYY-MM-DD
    std::optional<std::string> timezone;    ///< "UTC" is the only accepted value

    query_builder build() const {
        query_builder q;
        q.add("start", start);
        q.add("end", end);
        q.add("timezone", timezone);
        return q;
    }
};

/// One market's state. An entry of `GET /v3/clock`.
struct market_session_clock {
    market_info market;
    uint64_t timestamp = 0;             ///< the time the clock was read at
    uint64_t next_market_open = 0;
    uint64_t next_market_close = 0;
    uint64_t phase_until = 0;           ///< when `phase` ends
    alpaca::market_phase phase = alpaca::market_phase::unknown;
    bool is_market_day = false;
};

inline void from_json(const json &j, market_session_clock &c) {
    STRUCT_FROM_JSON(j, c, market);
    TIMESTAMP_FROM_JSON(j, c, timestamp);
    TIMESTAMP_FROM_JSON(j, c, next_market_open);
    TIMESTAMP_FROM_JSON(j, c, next_market_close);
    TIMESTAMP_FROM_JSON(j, c, phase_until);
    ENUM_FROM_JSON_WITH(j, c, phase, to_market_phase);
    BOOL_FROM_JSON(j, c, is_market_day);
}

/// Query parameters for `GET /v3/clock`.
struct market_clock_query {
    /// Market codes, e.g. {"NYSE", "NASDAQ", "BOATS"}. The overnight ATSs are `BOATS`/`OCEA`
    /// (Blue Ocean) and `BOSS`/`BRUCE` (Bruce).
    std::vector<std::string> markets;
    std::optional<std::string> time;    ///< RFC-3339; reads the clocks at this time instead of now

    query_builder build() const {
        query_builder q;
        q.add("markets", markets);
        q.add("time", time);
        return q;
    }
};

}   // namespace alpaca
