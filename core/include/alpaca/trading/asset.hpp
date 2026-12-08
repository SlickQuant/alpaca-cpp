// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Slick Quant
// https://github.com/SlickQuant/alpaca-cpp

#pragma once

#include <algorithm>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include <alpaca/common.hpp>
#include <alpaca/utils.hpp>

namespace alpaca {

using json = nlohmann::json;

/// A tradable instrument. `GET /v2/assets` and `GET /v2/assets/{symbol_or_asset_id}`.
struct asset {
    std::string id;
    std::string symbol;
    std::string name;
    alpaca::asset_class asset_class = alpaca::asset_class::unknown;
    alpaca::asset_exchange exchange = alpaca::asset_exchange::unknown;
    alpaca::asset_status status = alpaca::asset_status::unknown;
    bool tradable = false;
    bool marginable = false;
    bool shortable = false;
    bool easy_to_borrow = false;
    bool fractionable = false;
    double maintenance_margin_requirement = 0.;
    double margin_requirement_long = 0.;
    double margin_requirement_short = 0.;
    /// Free-form flags: "ptp_no_exception", "ptp_with_exception", "ipo", "has_options",
    /// "options_late_close", "fractional_eh_enabled", "overnight_tradable", "overnight_halted".
    std::vector<std::string> attributes;
    // Crypto only: Alpaca leaves these out for every other class.
    std::optional<double> min_order_size;
    std::optional<double> min_trade_increment;
    std::optional<double> price_increment;

    bool has_attribute(std::string_view attribute) const noexcept {
        return std::ranges::find(attributes, attribute) != attributes.end();
    }

    /// Eligible for the overnight session (8 PM to 4 AM ET).
    bool overnight_tradable() const noexcept { return has_attribute("overnight_tradable"); }

    /// Overnight-eligible but halted, e.g. around a corporate action.
    bool overnight_halted() const noexcept { return has_attribute("overnight_halted"); }
};

inline void from_json(const json &j, asset &a) {
    VARIABLE_FROM_JSON(j, a, id);
    VARIABLE_FROM_JSON(j, a, symbol);
    VARIABLE_FROM_JSON(j, a, name);
    // The assets endpoint spells the field "class"; orders and positions spell it "asset_class".
    ENUM_FROM_JSON_KEY(j, a, asset_class, "class", to_asset_class);
    ENUM_FROM_JSON_KEY(j, a, asset_class, "asset_class", to_asset_class);
    ENUM_FROM_JSON_WITH(j, a, exchange, to_asset_exchange);
    ENUM_FROM_JSON_WITH(j, a, status, to_asset_status);
    BOOL_FROM_JSON(j, a, tradable);
    BOOL_FROM_JSON(j, a, marginable);
    BOOL_FROM_JSON(j, a, shortable);
    BOOL_FROM_JSON(j, a, easy_to_borrow);
    BOOL_FROM_JSON(j, a, fractionable);
    DOUBLE_FROM_JSON(j, a, maintenance_margin_requirement);
    DOUBLE_FROM_JSON(j, a, margin_requirement_long);
    DOUBLE_FROM_JSON(j, a, margin_requirement_short);
    VARIABLE_FROM_JSON(j, a, attributes);
    OPTIONAL_DOUBLE_FROM_JSON(j, a, min_order_size);
    OPTIONAL_DOUBLE_FROM_JSON(j, a, min_trade_increment);
    OPTIONAL_DOUBLE_FROM_JSON(j, a, price_increment);
}

/// Writes an asset the way the assets endpoint sends it, with the class under `"class"`.
inline void to_json(json &j, const asset &a) {
    j = json::object();
    VARIABLE_TO_JSON(j, a, id);
    VARIABLE_TO_JSON(j, a, symbol);
    VARIABLE_TO_JSON(j, a, name);
    ENUM_TO_JSON_KEY(j, a, asset_class, "class");
    ENUM_TO_JSON(j, a, exchange);
    ENUM_TO_JSON(j, a, status);
    VARIABLE_TO_JSON(j, a, tradable);
    VARIABLE_TO_JSON(j, a, marginable);
    VARIABLE_TO_JSON(j, a, shortable);
    VARIABLE_TO_JSON(j, a, easy_to_borrow);
    VARIABLE_TO_JSON(j, a, fractionable);
    // A bare number on the wire, where the two requirements below are quoted.
    const double mmr = a.maintenance_margin_requirement;
    j["maintenance_margin_requirement"] = std::trunc(mmr) == mmr ? json(static_cast<int64_t>(mmr)) : json(mmr);
    DOUBLE_TO_JSON(j, a, margin_requirement_long);
    DOUBLE_TO_JSON(j, a, margin_requirement_short);
    VARIABLE_TO_JSON(j, a, attributes);
    DOUBLE_TO_JSON_IF_SET(j, a, min_order_size);
    DOUBLE_TO_JSON_IF_SET(j, a, min_trade_increment);
    DOUBLE_TO_JSON_IF_SET(j, a, price_increment);
}

/// Query parameters for `GET /v2/assets`.
struct asset_query {
    std::optional<alpaca::asset_status> status;
    std::optional<alpaca::asset_class> asset_class;
    std::optional<alpaca::asset_exchange> exchange;
    /// Matches assets carrying any listed attribute, e.g. {"overnight_tradable"}.
    std::vector<std::string> attributes;

    query_builder build() const {
        query_builder q;
        q.add("status", status);
        q.add("asset_class", asset_class);
        q.add("exchange", exchange);
        q.add("attributes", attributes);
        return q;
    }
};

}   // namespace alpaca
