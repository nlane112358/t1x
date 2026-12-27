#include "strategy/types.hpp"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <variant>

using nlohmann::json;
using namespace strategy;

TEST(StrategyTypesTest, ContractMatchingTickRoundingAndQuotes) {
    const auto aapl_sym = ContractSpec::stock("aapl", "nasdaq", "usd");
    EXPECT_EQ(aapl_sym.symbol, "AAPL");
    EXPECT_EQ(aapl_sym.exchange, "NASDAQ");
    EXPECT_EQ(aapl_sym.sec_type, "STK");

    ContractSpec aapl_resolved = aapl_sym;
    aapl_resolved.con_id = 265598;
    EXPECT_TRUE(aapl_sym.matches(aapl_resolved));

    ContractSpec msft_resolved = ContractSpec::stock("MSFT");
    msft_resolved.con_id = 272093;
    EXPECT_FALSE(aapl_resolved.matches(msft_resolved));

    const auto es_dec = ContractSpec::future("ES", "202612", "CME", "USD", "50");
    const auto es_mar = ContractSpec::future("ES", "202703", "CME", "USD", "50");
    EXPECT_FALSE(es_dec.matches(es_mar));

    ResolvedContract equity_rc{};
    equity_rc.min_tick = 0.01;
    EXPECT_DOUBLE_EQ(equity_rc.round_price(189.126), 189.13);
    EXPECT_DOUBLE_EQ(equity_rc.round_price(189.124), 189.12);

    ResolvedContract fut_rc{};
    fut_rc.min_tick = 0.25;
    EXPECT_DOUBLE_EQ(fut_rc.round_price(5812.36), 5812.25);
    EXPECT_DOUBLE_EQ(fut_rc.round_price(5812.38), 5812.50);

    QuoteSnapshot quote{};
    quote.bid = 100.00;
    quote.ask = 100.10;
    quote.last = 100.04;
    ASSERT_TRUE(quote.mid_price().has_value());
    EXPECT_DOUBLE_EQ(*quote.mid_price(), 100.05);
    EXPECT_DOUBLE_EQ(*quote.reference_price(Side::Buy), 100.10);
    EXPECT_DOUBLE_EQ(*quote.reference_price(Side::Sell), 100.00);
    EXPECT_DOUBLE_EQ(*quote.reference_price(), 100.04);
}

TEST(StrategyTypesTest, OrderBuilderRoundTripsBrokerWireFormat) {
    const OrderRequest order = OrderBuilder::buy(ContractSpec::stock("SPY"), 25.0)
        .client_id("sma-spy:1")
        .limit(590.25)
        .tif(TimeInForce::Day)
        .outside_rth(false)
        .account("DU123456")
        .bracket(602.00, 584.50, TimeInForce::Gtc)
        .build();

    EXPECT_TRUE(order.is_bracket());
    const json wire = order;
    EXPECT_EQ(wire.at("client_order_id"), "sma-spy:1");
    EXPECT_EQ(wire.at("action"), "BUY");
    EXPECT_EQ(wire.at("order_type"), "LMT");
    EXPECT_DOUBLE_EQ(wire.at("quantity").get<double>(), 25.0);
    EXPECT_DOUBLE_EQ(wire.at("limit_price").get<double>(), 590.25);
    EXPECT_DOUBLE_EQ(wire.at("take_profit_price").get<double>(), 602.00);
    EXPECT_DOUBLE_EQ(wire.at("stop_loss_price").get<double>(), 584.50);
    EXPECT_EQ(wire.at("child_tif"), "GTC");

    const auto decoded = wire.get<OrderRequest>();
    EXPECT_EQ(decoded.client_order_id, "sma-spy:1");
    EXPECT_EQ(decoded.contract.symbol, "SPY");
    EXPECT_EQ(decoded.take_profit_price, 602.00);
    EXPECT_EQ(decoded.stop_loss_price, 584.50);
}

TEST(StrategyTypesTest, ParsesAllBrokerPushEventTopicsAndStreamErrors) {
    // 1. L1 mkt_data tick
    const auto tick_l1 = parse_broker_event(R"({
        "event":"tick","seq":1,"ts":1700000001,
        "data":{"source":"mkt_data","req_id":10,"symbol":"aapl","con_id":265598,"field":"LAST","price":191.25,
                "quote":{"req_id":10,"symbol":"AAPL","con_id":265598,"sec_type":"STK","currency":"USD","last":191.25,"updated_at_ms":1700000001}}
    })");
    ASSERT_TRUE(tick_l1.has_value()) << tick_l1.error();
    ASSERT_TRUE(std::holds_alternative<TickEvent>(*tick_l1));
    const auto& t1 = std::get<TickEvent>(*tick_l1);
    EXPECT_EQ(t1.header.seq, 1U);
    EXPECT_EQ(t1.symbol, "AAPL");
    EXPECT_EQ(t1.price, 191.25);
    ASSERT_TRUE(t1.quote.has_value());
    EXPECT_EQ(t1.quote->last, 191.25);

    // 2. Tick-by-tick BidAsk
    const auto tick_ba = parse_broker_event(R"({
        "event":"tick","seq":2,"ts":1700000002,
        "data":{"source":"tick_by_tick_bid_ask","req_id":11,"symbol":"SPY","con_id":756733,"time":1700000,"bid":590.1,"ask":590.2,"bid_size":10,"ask_size":12}
    })");
    ASSERT_TRUE(tick_ba.has_value());
    const auto& t2 = std::get<TickEvent>(*tick_ba);
    EXPECT_EQ(t2.bid, 590.1);
    EXPECT_EQ(t2.ask, 590.2);

    // 3. Fatal stream teardown on bar topic converts into RiskEvent::StreamError
    const auto bar_err = parse_broker_event(R"({
        "event":"bar","seq":3,"ts":1700000003,
        "data":{"source":"bar","req_id":42,"code":10089,"error":"Requested market data requires additional subscription"}
    })");
    ASSERT_TRUE(bar_err.has_value());
    ASSERT_TRUE(std::holds_alternative<RiskEvent>(*bar_err));
    const auto& r_err = std::get<RiskEvent>(*bar_err);
    EXPECT_EQ(r_err.type, RiskEventType::StreamError);
    EXPECT_EQ(r_err.stream_req_id, 42);
    EXPECT_EQ(r_err.error_code, 10089);

    // 4. Normal bar update
    const auto bar_ok = parse_broker_event(R"({
        "event":"bar","seq":4,"ts":1700000004,
        "data":{"req_id":12,"symbol":"SPY","bar":{"time":"20261227 10:00:00","open":589,"high":591,"low":588.5,"close":590.5,"volume":12000,"count":90,"wap":590.1}}
    })");
    ASSERT_TRUE(bar_ok.has_value());
    EXPECT_DOUBLE_EQ(std::get<BarEvent>(*bar_ok).bar.close, 590.5);

    // 5. Position, Account, PnL (account & position)
    ASSERT_TRUE(std::holds_alternative<PositionEvent>(*parse_broker_event(
        R"({"event":"position","seq":5,"ts":1,"data":{"positions":[{"account":"DU1","con_id":265598,"symbol":"AAPL","sec_type":"STK","exchange":"NASDAQ","currency":"USD","position":50,"avg_cost":180.0}]}})")));
    ASSERT_TRUE(std::holds_alternative<AccountEvent>(*parse_broker_event(
        R"({"event":"account","seq":6,"ts":1,"data":{"account":"DU1","base_currency":"USD","net_liquidation":125000.0,"cash_by_currency":{"USD":50000.0},"updated_at_ms":1}})")));

    const auto pnl_pos = parse_broker_event(
        R"({"event":"pnl","seq":7,"ts":1,"data":{"type":"position","pnl":{"account":"DU1","con_id":265598,"symbol":"AAPL","position":50,"daily_pnl":210.5,"updated_at_ms":1}}})");
    ASSERT_TRUE(pnl_pos.has_value());
    EXPECT_TRUE(std::get<PnLEvent>(*pnl_pos).is_position);
    EXPECT_DOUBLE_EQ(*std::get<PnLEvent>(*pnl_pos).position_pnl->daily_pnl, 210.5);

    // 6. Order status, Execution, Commission, Connection, Risk
    ASSERT_TRUE(std::holds_alternative<OrderStatusEvent>(*parse_broker_event(
        R"({"event":"order_status","seq":8,"ts":1,"data":{"order_id":101,"client_order_id":"s:1","action":"BUY","order_type":"LMT","total_quantity":10,"filled":10,"remaining":0,"status":"Filled"}})")));
    ASSERT_TRUE(std::holds_alternative<ExecutionEvent>(*parse_broker_event(
        R"({"event":"execution","seq":9,"ts":1,"data":{"exec_id":"e1","order_id":101,"client_order_id":"s:1","side":"BOT","shares":10,"price":190.0}})")));
    ASSERT_TRUE(std::holds_alternative<CommissionEvent>(*parse_broker_event(
        R"({"event":"commission","seq":10,"ts":1,"data":{"exec_id":"e1","currency":"USD","commission_and_fees":1.05,"realized_pnl":null}})")));

    const auto conn = parse_broker_event(
        R"({"event":"connection","seq":11,"ts":1,"data":{"connected":false,"reason":"gateway socket disconnected"}})");
    ASSERT_TRUE(conn.has_value());
    EXPECT_FALSE(std::get<ConnectionEvent>(*conn).connected);
    EXPECT_EQ(std::get<ConnectionEvent>(*conn).message, "gateway socket disconnected");

    const auto lag = parse_broker_event(
        R"({"event":"risk","seq":0,"ts":1,"data":{"type":"subscriber_lag","dropped_events":19}})");
    ASSERT_TRUE(lag.has_value());
    EXPECT_EQ(std::get<RiskEvent>(*lag).type, RiskEventType::SubscriberLag);
    EXPECT_EQ(std::get<RiskEvent>(*lag).dropped_events, 19U);

    // Malformed payloads fail cleanly without throwing
    EXPECT_FALSE(parse_broker_event("{bad json").has_value());
    EXPECT_FALSE(parse_broker_event(R"({"event":"unknown_topic","data":{}})").has_value());
}
