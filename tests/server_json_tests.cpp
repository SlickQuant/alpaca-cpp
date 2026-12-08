// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Slick Quant
// https://github.com/SlickQuant/alpaca-cpp
//
// Offline tests of the server-side direction: models written the way Alpaca sends them, and
// request bodies read the way Alpaca receives them. Each payload is a whole response in the
// shape Alpaca sends today, so writing a parsed one back must give its keys and values again.

#include <gtest/gtest.h>

#include <alpaca/streaming/stream_message.hpp>
#include <alpaca/trading/account.hpp>
#include <alpaca/trading/asset.hpp>
#include <alpaca/trading/calendar.hpp>
#include <alpaca/trading/order.hpp>
#include <alpaca/trading/position.hpp>

#include <cstdlib>
#include <string>

namespace alpaca::tests {

namespace {

bool as_number(const std::string &text, double &out) {
    char *end = nullptr;
    out = std::strtod(text.c_str(), &end);
    return !text.empty() && end == text.c_str() + text.size();
}

/// Where `written` departs from `sent`, or empty when it says the same thing. JSON types must
/// match, but quoted numbers compare as numbers and timestamps as instants: "100.0" and "100",
/// or a -05:00 offset and the same instant in Z, are one value. Numbers compare exactly, so a
/// writer that drops a digit shows up here.
std::string wire_difference(const json &sent, const json &written, const std::string &path) {
    const auto differ = [&] { return path + ": sent " + sent.dump() + ", wrote " + written.dump(); };
    if (sent.is_number() && written.is_number()) {
        return sent.get<double>() == written.get<double>() ? std::string{} : differ();
    }
    if (sent.type() != written.type()) {
        return differ();
    }
    if (sent.is_object()) {
        for (const auto &[key, value] : sent.items()) {
            if (!written.contains(key)) {
                return path + "." + key + ": not written";
            }
            if (auto found = wire_difference(value, written[key], path + "." + key); !found.empty()) {
                return found;
            }
        }
        for (const auto &[key, value] : written.items()) {
            if (!sent.contains(key)) {
                return path + "." + key + ": written but never sent";
            }
        }
        return {};
    }
    if (sent.is_array()) {
        if (sent.size() != written.size()) {
            return differ();
        }
        for (size_t i = 0; i < sent.size(); ++i) {
            if (auto found = wire_difference(sent[i], written[i], path + "[" + std::to_string(i) + "]"); !found.empty()) {
                return found;
            }
        }
        return {};
    }
    if (sent.is_string() && sent != written) {
        const auto &a = sent.get_ref<const std::string &>();
        const auto &b = written.get_ref<const std::string &>();
        double x = 0.;
        double y = 0.;
        const bool same_time = to_nanoseconds(a) != 0 && to_nanoseconds(a) == to_nanoseconds(b);
        const bool same_number = as_number(a, x) && as_number(b, y) && x == y;
        return same_time || same_number ? std::string{} : differ();
    }
    return sent == written ? std::string{} : differ();
}

/// Parses `payload` into `Model` and writes it back: the result must say what the payload said.
template <typename Model>
void expect_written_back(const json &payload) {
    const json written = payload.get<Model>();
    EXPECT_EQ(wire_difference(payload, written, "$"), "");
}

/// A body the client writes reads back as the same request, so writing it again gives the body.
template <typename Request>
void expect_read_back(const Request &request) {
    const json body = request.to_json();
    EXPECT_EQ(body.get<Request>().to_json(), body) << body.dump();
}

constexpr const char *filled_order = R"({
    "id": "61e69015-8549-4bfd-b9c3-01e75843f47d",
    "client_order_id": "eb9e2aaa-f71a-4f51-b5b4-52a6c565dad4",
    "created_at": "2024-03-16T18:38:01.942282Z",
    "updated_at": "2024-03-16T18:38:02.123456Z",
    "submitted_at": "2024-03-16T18:38:01.937734Z",
    "filled_at": "2024-03-16T18:38:02.123456Z",
    "expired_at": null,
    "canceled_at": null,
    "failed_at": null,
    "replaced_at": null,
    "replaced_by": null,
    "replaces": null,
    "asset_id": "b0b6dd9d-8b9b-48a9-ba46-b9d54906e415",
    "symbol": "AAPL",
    "asset_class": "us_equity",
    "notional": null,
    "qty": "1.5",
    "filled_qty": "1.5",
    "filled_avg_price": "123.123456789123",
    "order_class": "simple",
    "order_type": "limit",
    "type": "limit",
    "side": "buy",
    "position_intent": "buy_to_open",
    "time_in_force": "day",
    "limit_price": "121.5",
    "stop_price": null,
    "status": "filled",
    "extended_hours": false,
    "legs": null,
    "trail_percent": null,
    "trail_price": null,
    "hwm": null,
    "subtag": null,
    "source": null,
    "expires_at": "2024-03-16T20:00:00Z"
})";

}   // namespace

// ---------------------------------------------------------------------------
// Orders
// ---------------------------------------------------------------------------

TEST(OrderJson, WritesAFilledOrderBack) {
    expect_written_back<order>(json::parse(filled_order));
}

TEST(OrderJson, AnOrderBuiltInCodeGoesOutAsAlpacaSendsIt) {
    order o;
    o.id = "abc";
    o.client_order_id = "mine";
    o.symbol = "AAPL";
    o.asset_class = asset_class::us_equity;
    o.side = order_side::buy;
    o.type = order_type::market;
    o.order_class = order_class::simple;
    o.time_in_force = time_in_force::day;
    o.status = order_status::new_;
    o.qty = 1.5;
    o.created_at = to_nanoseconds("2024-03-16T18:38:01.942282Z");

    const json j = o;
    EXPECT_EQ(j["qty"].get<std::string>(), "1.5");
    EXPECT_EQ(j["filled_qty"].get<std::string>(), "0");
    EXPECT_EQ(j["type"].get<std::string>(), "market");
    EXPECT_EQ(j["order_type"].get<std::string>(), "market");
    EXPECT_EQ(j["status"].get<std::string>(), "new");
    EXPECT_EQ(j["created_at"].get<std::string>(), "2024-03-16T18:38:01.942282000Z");
    // Unset reads as null, never as a zero price or the epoch.
    EXPECT_TRUE(j["limit_price"].is_null());
    EXPECT_TRUE(j["filled_avg_price"].is_null());
    EXPECT_TRUE(j["filled_at"].is_null());
    EXPECT_TRUE(j["replaced_by"].is_null());
    EXPECT_TRUE(j["position_intent"].is_null());
    EXPECT_TRUE(j["legs"].is_null());
    EXPECT_FALSE(j.contains("ratio_qty"));

    const auto back = j.get<order>();
    EXPECT_EQ(back.created_at, o.created_at);
    EXPECT_EQ(back.status, order_status::new_);
    EXPECT_DOUBLE_EQ(back.qty.value_or(0.), 1.5);
    EXPECT_FALSE(back.limit_price.has_value());
}

TEST(OrderJson, WritesLegsAndTheirRatios) {
    order take_profit;
    take_profit.id = "tp";
    take_profit.limit_price = 130.;
    order option_leg;
    option_leg.id = "leg";
    option_leg.ratio_qty = 2.;
    order parent;
    parent.id = "parent";
    parent.order_class = order_class::bracket;
    parent.legs = {take_profit, option_leg};

    const json j = parent;
    ASSERT_TRUE(j["legs"].is_array());
    ASSERT_EQ(j["legs"].size(), 2u);
    EXPECT_FALSE(j["legs"][0].contains("ratio_qty"));
    EXPECT_EQ(j["legs"][1]["ratio_qty"].get<std::string>(), "2");

    const auto back = j.get<order>();
    ASSERT_EQ(back.legs.size(), 2u);
    EXPECT_DOUBLE_EQ(back.legs[0].limit_price.value_or(0.), 130.);
    EXPECT_DOUBLE_EQ(back.legs[1].ratio_qty.value_or(0.), 2.);
}

TEST(OrderJson, KeepsEveryDigitOfAPrice) {
    order o;
    o.filled_avg_price = 123.123456789123;
    const json j = o;
    EXPECT_EQ(j["filled_avg_price"].get<std::string>(), "123.123456789123");
    EXPECT_EQ(j.get<order>().filled_avg_price, o.filled_avg_price);
}

TEST(CancelOrderResultJson, WritesTheResultBack) {
    expect_written_back<cancel_order_result>(json::parse(R"({"id":"61e69015","status":200})"));
}

// ---------------------------------------------------------------------------
// Account, positions, assets
// ---------------------------------------------------------------------------

TEST(AccountJson, WritesAnAccountBack) {
    // Levels and the crypto tier are bare numbers, as a live paper account sends them.
    // intraday_adjustments is an integer in the model, and its live typing is unconfirmed.
    expect_written_back<account>(json::parse(R"({
        "id": "904837e3-3b76-47ec-b432-046db621571b",
        "account_number": "PA3ALX2VJUKW",
        "status": "ACTIVE",
        "crypto_status": "ACTIVE",
        "options_approved_level": 3,
        "options_trading_level": 3,
        "currency": "USD",
        "buying_power": "400000.32",
        "regt_buying_power": "200000.16",
        "daytrading_buying_power": "400000.32",
        "effective_buying_power": "400000.32",
        "non_marginable_buying_power": "100000.08",
        "options_buying_power": "200000.16",
        "bod_dtbp": "400000.32",
        "cash": "100000.08",
        "accrued_fees": "0",
        "pending_transfer_in": "0",
        "pending_transfer_out": "0",
        "pending_reg_taf_fees": "0.03",
        "portfolio_value": "100000.08",
        "pattern_day_trader": false,
        "trading_blocked": false,
        "transfers_blocked": false,
        "account_blocked": false,
        "created_at": "2019-06-12T22:47:07.99658Z",
        "trade_suspended_by_user": false,
        "multiplier": "4",
        "shorting_enabled": true,
        "equity": "100000.08",
        "last_equity": "99872.11",
        "long_market_value": "0",
        "short_market_value": "0",
        "position_market_value": "0",
        "initial_margin": "0",
        "maintenance_margin": "0",
        "last_maintenance_margin": "0",
        "sma": "0",
        "daytrade_count": 3,
        "intraday_adjustments": 0,
        "balance_asof": "2024-05-30",
        "crypto_tier": 1
    })"));
}

TEST(AccountJson, UnsetLevelsAndTierGoOutAsNull) {
    const json j = account{};
    EXPECT_TRUE(j["options_approved_level"].is_null());
    EXPECT_TRUE(j["crypto_tier"].is_null());
    EXPECT_TRUE(j["status"].is_null());
    EXPECT_TRUE(j["balance_asof"].is_null());
}

TEST(PositionJson, WritesAPositionBack) {
    expect_written_back<position>(json::parse(R"({
        "asset_id": "904837e3-3b76-47ec-b432-046db621571b",
        "symbol": "AAPL",
        "exchange": "NASDAQ",
        "asset_class": "us_equity",
        "asset_marginable": true,
        "avg_entry_price": "100.0",
        "qty": "-5",
        "qty_available": "-4",
        "side": "short",
        "market_value": "-600.0",
        "cost_basis": "-500.0",
        "unrealized_pl": "-100.0",
        "unrealized_plpc": "-0.2",
        "unrealized_intraday_pl": "-5.0",
        "unrealized_intraday_plpc": "-0.0084033613445378",
        "current_price": "120.0",
        "lastday_price": "119.0",
        "change_today": "0.0084033613445378"
    })"));
}

TEST(PositionJson, KeepsEveryDigitOfAPLRatio) {
    position p;
    p.unrealized_plpc = -0.0013425823233392;
    p.change_today = 0.1 + 0.2;
    const json j = p;
    EXPECT_EQ(j["unrealized_plpc"].get<std::string>(), "-0.0013425823233392");
    const auto back = j.get<position>();
    EXPECT_EQ(back.unrealized_plpc, p.unrealized_plpc);
    EXPECT_EQ(back.change_today, p.change_today);
}

TEST(ClosePositionResultJson, CarriesTheOrderOnlyWhenAccepted) {
    json accepted = json::parse(R"({"symbol":"AAPL","status":200})");
    accepted["body"] = json::parse(filled_order);
    expect_written_back<close_position_result>(accepted);

    const json refused = close_position_result{"MSFT", 403, {}};
    EXPECT_FALSE(refused.contains("body"));
}

TEST(AssetJson, WritesAStockBack) {
    expect_written_back<asset>(json::parse(R"({
        "id": "b0b6dd9d-8b9b-48a9-ba46-b9d54906e415",
        "class": "us_equity",
        "exchange": "NASDAQ",
        "symbol": "AAPL",
        "name": "Apple Inc. Common Stock",
        "status": "active",
        "tradable": true,
        "marginable": true,
        "maintenance_margin_requirement": 30,
        "margin_requirement_long": "30",
        "margin_requirement_short": "30",
        "shortable": true,
        "easy_to_borrow": true,
        "fractionable": true,
        "attributes": ["fractional_eh_enabled", "has_options"]
    })"));
}

TEST(AssetJson, WritesACryptoPairWithItsIncrements) {
    const json payload = json::parse(R"({
        "id": "276e2673-764b-4ab6-a611-caf665ca6340",
        "class": "crypto",
        "exchange": "CRYPTO",
        "symbol": "BTC/USD",
        "name": "Bitcoin  / US Dollar",
        "status": "active",
        "tradable": true,
        "marginable": false,
        "maintenance_margin_requirement": 100,
        "margin_requirement_long": "100",
        "margin_requirement_short": "100",
        "shortable": false,
        "easy_to_borrow": false,
        "fractionable": true,
        "attributes": [],
        "min_order_size": "0.000016",
        "min_trade_increment": "0.000000001",
        "price_increment": "1"
    })");
    expect_written_back<asset>(payload);

    const auto pair = payload.get<asset>();
    EXPECT_DOUBLE_EQ(pair.min_order_size.value_or(0.), 0.000016);
    EXPECT_DOUBLE_EQ(pair.min_trade_increment.value_or(0.), 0.000000001);
    EXPECT_DOUBLE_EQ(pair.price_increment.value_or(0.), 1.);
}

// ---------------------------------------------------------------------------
// Clock and calendar
// ---------------------------------------------------------------------------

TEST(CalendarJson, WritesADayBack) {
    expect_written_back<calendar_day>(json::parse(R"({
        "date": "2025-01-02",
        "open": "09:30",
        "close": "16:00",
        "session_open": "0400",
        "session_close": "2000",
        "settlement_date": "2025-01-03"
    })"));
}

TEST(ClockJson, WritesTheClockBack) {
    expect_written_back<market_clock>(json::parse(R"({
        "timestamp": "2024-01-03T14:30:00.000000000-05:00",
        "is_open": true,
        "next_open": "2024-01-04T09:30:00-05:00",
        "next_close": "2024-01-03T16:00:00-05:00"
    })"));
}

// ---------------------------------------------------------------------------
// Trade updates
// ---------------------------------------------------------------------------

TEST(TradeUpdateJson, WritesAFillBack) {
    json fill = json::parse(R"({
        "event": "fill",
        "execution_id": "2f63ea93-423d-4169-b3f6-3fdafc10c418",
        "position_qty": "1.5",
        "price": "123.123456789123",
        "qty": "1.5",
        "timestamp": "2024-03-16T18:38:02.123456Z"
    })");
    fill["order"] = json::parse(filled_order);
    expect_written_back<trade_update>(fill);
}

TEST(TradeUpdateJson, ANewOrderGoesOutWithoutExecutionFields) {
    json created = json::parse(R"({"event": "new", "timestamp": "2024-03-16T18:38:01.942282Z"})");
    created["order"] = json::parse(filled_order);
    expect_written_back<trade_update>(created);
}

// ---------------------------------------------------------------------------
// Request bodies
// ---------------------------------------------------------------------------

TEST(OrderRequestJson, ReadsEveryShapeTheClientWrites) {
    expect_read_back(order_request::market("AAPL", 10, order_side::buy));
    expect_read_back(order_request::market_notional("AAPL", 250.5, order_side::buy));
    expect_read_back(order_request::limit("BTC/USD", 0.0015, order_side::sell, 64000.5, time_in_force::gtc));
    expect_read_back(order_request::stop("AAPL", 5, order_side::sell, 180));
    expect_read_back(order_request::stop_limit("AAPL", 5, order_side::sell, 180, 179.5));
    expect_read_back(order_request::trailing_stop_price("AAPL", 5, order_side::sell, 1.25));
    expect_read_back(order_request::trailing_stop_percent("AAPL", 5, order_side::sell, 0.5));
    expect_read_back(order_request::bracket(order_request::limit("AAPL", 10, order_side::buy, 190), 200, 180, 179.5));
    expect_read_back(order_request::multi_leg(
        {{"AAPL250117C00200000", 1, order_side::buy, position_intent::buy_to_open},
         {"AAPL250117C00210000", 1, order_side::sell, std::nullopt}},
        2));

    auto flagged = order_request::limit("AAPL", 1, order_side::buy, 190);
    flagged.order_class = order_class::simple;
    flagged.extended_hours = true;
    flagged.client_order_id = "my-id";
    flagged.position_intent = position_intent::buy_to_open;
    expect_read_back(flagged);
}

TEST(OrderRequestJson, FieldsLeftOutStayUnset) {
    const auto r = json::parse(R"({"symbol":"AAPL","side":"buy","type":"market","qty":"1"})").get<order_request>();
    // Not the `day` a caller starts from, so a server can tell it was never sent.
    EXPECT_EQ(r.time_in_force, time_in_force::unknown);
    EXPECT_FALSE(r.limit_price.has_value());
    EXPECT_FALSE(r.notional.has_value());
    EXPECT_FALSE(r.order_class.has_value());
    EXPECT_FALSE(r.client_order_id.has_value());
    EXPECT_FALSE(r.extended_hours.has_value());
    EXPECT_FALSE(r.take_profit.has_value());
    EXPECT_TRUE(r.legs.empty());
}

TEST(OrderRequestJson, UnrecognisedValuesReadAsUnknown) {
    const auto r = json::parse(R"({"side":"long","type":"stop_market","time_in_force":"gtd","order_class":"otoco"})")
                       .get<order_request>();
    EXPECT_EQ(r.side, order_side::unknown);
    EXPECT_EQ(r.type, order_type::unknown);
    EXPECT_EQ(r.time_in_force, time_in_force::unknown);
    ASSERT_TRUE(r.order_class.has_value());
    EXPECT_EQ(*r.order_class, order_class::unknown);
}

TEST(OrderRequestJson, NumbersMayArriveUnquoted) {
    const auto r = json::parse(R"({"qty":2,"limit_price":190.25})").get<order_request>();
    EXPECT_DOUBLE_EQ(r.qty.value_or(0.), 2.);
    EXPECT_DOUBLE_EQ(r.limit_price.value_or(0.), 190.25);
}

TEST(ReplaceOrderRequestJson, ReadsOnlyTheFieldsSent) {
    replace_order_request sent;
    sent.qty = 3;
    sent.limit_price = 191.5;
    sent.time_in_force = time_in_force::gtc;
    sent.client_order_id = "new-id";
    expect_read_back(sent);

    const auto partial = json::parse(R"({"limit_price":"192"})").get<replace_order_request>();
    EXPECT_FALSE(partial.qty.has_value());
    EXPECT_DOUBLE_EQ(partial.limit_price.value_or(0.), 192.);
    EXPECT_FALSE(partial.time_in_force.has_value());
}

}   // namespace alpaca::tests
