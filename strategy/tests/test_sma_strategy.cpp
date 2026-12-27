#include "mock_broker_client.hpp"
#include "strategy/engine.hpp"
#include "strategy/registry.hpp"
#include "strategy/strategies/sma_crossover.hpp"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <string>

using nlohmann::json;
using namespace strategy;
using strategy::testing_util::MockBrokerClient;

namespace {

BarData bar_at(std::string time, double close) {
    return BarData{
        .time = std::move(time),
        .open = close,
        .high = close,
        .low = close,
        .close = close,
        .volume = 500.0,
        .count = 5,
        .wap = close,
    };
}

} // namespace

TEST(SmaCrossoverStrategyTest, EntersBracketOnBullishCrossAndFlattensCancellingExitsOnBearishCross) {
    MockBrokerClient client;
    client.register_contract("SPY", 756733, 0.01);

    // Fast = 2, Slow = 4.
    // Completed warmup bars: [100, 100, 98, 96] -> fast=(98+96)/2=97, slow=(100+100+98+96)/4=98.5 (regime = -1).
    // Tail forming bar: 10:00 @ 95.
    client.set_warmup_bars("SPY", {
        bar_at("20261227 09:40:00", 100.0),
        bar_at("20261227 09:45:00", 100.0),
        bar_at("20261227 09:50:00", 98.0),
        bar_at("20261227 09:55:00", 96.0),
        bar_at("20261227 10:00:00", 95.0),
    });

    auto strat_res = StrategyRegistry::global().create("sma_crossover", json{
        {"id", "sma-spy"},
        {"symbol", "SPY"},
        {"fast_period", 2},
        {"slow_period", 4},
        {"order_quantity", 10.0},
        {"allow_short", false},
        {"limit_slippage_bps", 0.0},
        {"take_profit_pct", 0.02},
        {"stop_loss_pct", 0.01},
    });
    ASSERT_TRUE(strat_res.has_value()) << strat_res.error();

    StrategyEngine engine(client);
    ASSERT_TRUE(engine.add_strategy(std::move(*strat_res)).has_value());
    ASSERT_TRUE(engine.initialize().has_value());

    // No orders placed during warmup.
    EXPECT_TRUE(client.placed_orders.empty());
    const int bar_req_id = client.bar_requests.at(0).first;

    // Update 10:00 forming bar to rally to 105.0, then roll to 10:05 to close 10:00 @ 105.0.
    // Window becomes [100, 98, 96, 105]: fast=(96+105)/2=100.5 > slow=99.75 -> bullish cross!
    engine.process_event(BarEvent{.req_id = bar_req_id, .symbol = "SPY", .bar = bar_at("20261227 10:00:00", 105.0)});
    EXPECT_TRUE(client.placed_orders.empty());

    engine.process_event(BarEvent{.req_id = bar_req_id, .symbol = "SPY", .bar = bar_at("20261227 10:05:00", 106.0)});
    ASSERT_EQ(client.placed_orders.size(), 1U);
    const OrderRequest& buy = client.placed_orders[0];
    EXPECT_EQ(buy.action, "BUY");
    EXPECT_EQ(buy.contract.con_id, 756733);
    EXPECT_DOUBLE_EQ(buy.quantity, 10.0);
    EXPECT_DOUBLE_EQ(*buy.limit_price, 105.00);
    ASSERT_TRUE(buy.take_profit_price.has_value());
    ASSERT_TRUE(buy.stop_loss_price.has_value());
    EXPECT_DOUBLE_EQ(*buy.take_profit_price, 107.10);
    EXPECT_DOUBLE_EQ(*buy.stop_loss_price, 103.95);

    // Simulate parent fill (order 1000 Filled) while child bracket legs 1001 (:tp) and 1002 (:sl) stay PreSubmitted.
    OrderRecord parent_filled = client.open_orders_state.at(0);
    parent_filled.status = "Filled";
    parent_filled.filled = 10.0;
    parent_filled.remaining = 0.0;
    client.open_orders_state[0] = parent_filled;
    engine.process_event(OrderStatusEvent{.order = parent_filled});
    engine.process_event(PositionEvent{
        .positions = {Position{
            .account = "DU123456",
            .con_id = 756733,
            .symbol = "SPY",
            .sec_type = "STK",
            .exchange = "SMART",
            .currency = "USD",
            .position = 10.0,
            .avg_cost = 105.0,
        }},
    });

    // Drop 10:05 to 90.0 and close it when 10:10 arrives:
    // Window [98, 96, 105, 90]: fast=(105+90)/2=97.5, slow=97.25 (still > slow).
    engine.process_event(BarEvent{.req_id = bar_req_id, .symbol = "SPY", .bar = bar_at("20261227 10:05:00", 90.0)});
    engine.process_event(BarEvent{.req_id = bar_req_id, .symbol = "SPY", .bar = bar_at("20261227 10:10:00", 88.0)});
    EXPECT_EQ(client.placed_orders.size(), 1U);

    // Close 10:10 @ 88.0 when 10:15 arrives:
    // Window [96, 105, 90, 88]: fast=89.0 < slow=94.75 -> bearish cross!
    // Strategy cancels working bracket exit legs (1001 & 1002) and submits SELL 10 @ 88.00 to flatten.
    engine.process_event(BarEvent{.req_id = bar_req_id, .symbol = "SPY", .bar = bar_at("20261227 10:15:00", 88.0)});
    EXPECT_EQ(client.cancelled_order_ids.size(), 2U);
    ASSERT_EQ(client.placed_orders.size(), 2U);
    const OrderRequest& sell = client.placed_orders[1];
    EXPECT_EQ(sell.action, "SELL");
    EXPECT_DOUBLE_EQ(sell.quantity, 10.0);
    EXPECT_DOUBLE_EQ(*sell.limit_price, 88.00);
    EXPECT_FALSE(sell.is_bracket());
}

TEST(SmaCrossoverStrategyTest, RejectsInvalidJsonConfigurations) {
    EXPECT_FALSE(SmaCrossoverStrategy::parse_config(json::array()).has_value());
    EXPECT_FALSE(SmaCrossoverStrategy::parse_config(json{{"fast_period", 20}, {"slow_period", 10}}).has_value());
    EXPECT_FALSE(SmaCrossoverStrategy::parse_config(json{{"order_quantity", 0}}).has_value());
    EXPECT_FALSE(SmaCrossoverStrategy::parse_config(json{{"stop_loss_pct", 1.5}}).has_value());
    EXPECT_FALSE(SmaCrossoverStrategy::parse_config(json{{"symbol", ""}}).has_value());
}
