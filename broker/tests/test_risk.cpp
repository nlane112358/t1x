#include "risk.hpp"

#include <gtest/gtest.h>

#include <map>
#include <string>
#include <vector>

namespace {

Config trading_config() {
    Config cfg;
    cfg.ibkr_host = "127.0.0.1";
    cfg.ibkr_port = 4002;
    cfg.client_id = 1;
    cfg.socket_path = "/tmp/ibkrd.sock";
    cfg.allow_trading = true;
    cfg.read_only_api = false;
    cfg.risk.max_order_notional = 10000.0;
    cfg.risk.max_position_size = 100.0;
    cfg.risk.max_daily_drawdown = 500.0;
    cfg.risk.max_daily_drawdown_pct = 0.05;
    cfg.risk.symbol_allowlist = {"AAPL", "MSFT"};
    return cfg;
}

OrderRequest limit_order(
    std::string client_order_id,
    std::string symbol,
    std::string action,
    double qty,
    double limit_price) {
    OrderRequest req;
    req.client_order_id = std::move(client_order_id);
    req.contract.symbol = std::move(symbol);
    req.contract.sec_type = "STK";
    req.contract.exchange = "SMART";
    req.contract.currency = "USD";
    req.action = std::move(action);
    req.quantity = qty;
    req.order_type = "LMT";
    req.limit_price = limit_price;
    req.tif = "DAY";
    return req;
}

} // namespace

TEST(RiskEngineTest, GatesBehindAllowTradingAndReadOnlyApi) {
    Config cfg = trading_config();
    cfg.allow_trading = false;
    RiskEngine no_allow(cfg);
    EXPECT_FALSE(no_allow.check_trading_enabled().has_value());
    EXPECT_NE(no_allow.check_trading_enabled().error().find("ALLOW_TRADING"), std::string::npos);

    cfg.allow_trading = true;
    cfg.read_only_api = true;
    RiskEngine read_only(cfg);
    EXPECT_FALSE(read_only.check_trading_enabled().has_value());
    EXPECT_NE(read_only.check_trading_enabled().error().find("READ_ONLY_API"), std::string::npos);
}

TEST(RiskEngineTest, EnforcesAllowlistNotionalAndMarketRefPrice) {
    RiskEngine risk(trading_config());

    // Disallowed symbol rejected.
    const auto bad_sym = risk.check_and_reserve(limit_order("o1", "TSLA", "BUY", 10, 100.0), 100.0, {}, {});
    EXPECT_FALSE(bad_sym.has_value());
    EXPECT_NE(bad_sym.error().find("ALLOWLIST"), std::string::npos);

    // Oversized notional rejected (60 * 200 = 12000 > 10000).
    const auto too_big = risk.check_and_reserve(limit_order("o2", "AAPL", "BUY", 60, 200.0), 200.0, {}, {});
    EXPECT_FALSE(too_big.has_value());
    EXPECT_NE(too_big.error().find("notional"), std::string::npos);

    // Market order without reference price fails closed.
    auto mkt = limit_order("o3", "AAPL", "BUY", 10, 100.0);
    mkt.order_type = "MKT";
    mkt.limit_price.reset();
    const auto no_ref = risk.check_and_reserve(mkt, std::nullopt, {}, {});
    EXPECT_FALSE(no_ref.has_value());
    EXPECT_NE(no_ref.error().find("reference price"), std::string::npos);

    // Option multiplier (100x) applied to notional check (2 * 60 * 100 = 12000 > 10000).
    auto opt = limit_order("o4", "AAPL", "BUY", 2, 60.0);
    opt.contract.sec_type = "OPT";
    const auto opt_big = risk.check_and_reserve(opt, 60.0, {}, {});
    EXPECT_FALSE(opt_big.has_value());
    EXPECT_NE(opt_big.error().find("notional"), std::string::npos);

    // Valid limit order passes.
    EXPECT_TRUE(risk.check_and_reserve(limit_order("o5", "AAPL", "BUY", 50, 150.0), 150.0, {}, {}).has_value());
}

TEST(RiskEngineTest, RejectsDuplicateClientOrderIdsAndHydratedIds) {
    RiskEngine risk(trading_config());

    auto bracket = limit_order("brk-1", "AAPL", "BUY", 10, 150.0);
    bracket.take_profit_price = 165.0;
    bracket.stop_loss_price = 140.0;
    ASSERT_TRUE(risk.check_and_reserve(bracket, 150.0, {}, {}).has_value());

    const auto dup = risk.check_and_reserve(limit_order("brk-1", "AAPL", "BUY", 5, 150.0), 150.0, {}, {});
    EXPECT_FALSE(dup.has_value());
    EXPECT_NE(dup.error().find("duplicate"), std::string::npos);

    // Derived child id also reserved.
    const auto dup_child = risk.check_and_reserve(limit_order("brk-1:tp", "AAPL", "BUY", 5, 150.0), 150.0, {}, {});
    EXPECT_FALSE(dup_child.has_value());

    // Hydrated orderRef from TWS also blocks duplicates.
    risk.record_seen_client_order_id("external-42");
    EXPECT_FALSE(risk.check_and_reserve(limit_order("external-42", "MSFT", "BUY", 1, 100.0), 100.0, {}, {}).has_value());

    // Release clears reservation only when pre-send failed.
    risk.release_reservation(bracket);
    EXPECT_TRUE(risk.check_and_reserve(bracket, 150.0, {}, {}).has_value());
}

TEST(RiskEngineTest, EnforcesPositionLimitsAndAllowsRiskReducingOrders) {
    RiskEngine risk(trading_config());
    std::vector<Position> positions = {
        Position{
            .account = "DU1",
            .con_id = 265598,
            .symbol = "AAPL",
            .sec_type = "STK",
            .exchange = "NASDAQ",
            .currency = "USD",
            .position = 80.0,
            .avg_cost = 100.0,
        },
    };
    std::map<long, OrderRecord> open_orders;
    OrderRecord working_buy;
    working_buy.order_id = 10;
    working_buy.contract.con_id = 265598;
    working_buy.contract.symbol = "AAPL";
    working_buy.contract.sec_type = "STK";
    working_buy.contract.currency = "USD";
    working_buy.action = "BUY";
    working_buy.total_quantity = 15.0;
    working_buy.remaining = 15.0;
    working_buy.status = "Submitted";
    open_orders[10] = working_buy;

    // Bracket exit SELL leg attached to parent should NOT block a SELL or inflate short exposure.
    OrderRecord exit_tp;
    exit_tp.order_id = 11;
    exit_tp.parent_id = 10;
    exit_tp.is_bracket_exit_leg = true;
    exit_tp.contract = working_buy.contract;
    exit_tp.action = "SELL";
    exit_tp.total_quantity = 15.0;
    exit_tp.remaining = 15.0;
    exit_tp.status = "PreSubmitted";
    open_orders[11] = exit_tp;

    // 80 + 15 + 10 = 105 > 100 -> rejected.
    const auto exceeds = risk.check_and_reserve(limit_order("p1", "AAPL", "BUY", 10, 50.0), 50.0, positions, open_orders);
    EXPECT_FALSE(exceeds.has_value());
    EXPECT_NE(exceeds.error().find("max_position_size"), std::string::npos);

    // 80 + 15 + 5 = 100 <= 100 -> allowed.
    EXPECT_TRUE(risk.check_and_reserve(limit_order("p2", "AAPL", "BUY", 5, 50.0), 50.0, positions, open_orders).has_value());

    // Oversized long position can still be reduced via SELL.
    positions[0].position = 150.0;
    open_orders.clear();
    EXPECT_TRUE(risk.check_and_reserve(limit_order("p3", "AAPL", "SELL", 50, 50.0), 50.0, positions, open_orders).has_value());
}

TEST(RiskEngineTest, TripsKillSwitchOnAbsoluteAndPercentDrawdown) {
    // Absolute drawdown ($500 limit)
    RiskEngine abs_risk(trading_config());
    EXPECT_FALSE(abs_risk.evaluate_pnl(-499.0, 100000.0));
    EXPECT_TRUE(abs_risk.evaluate_pnl(-500.0, 100000.0));
    // Subsequent evaluations return false because already latched.
    EXPECT_FALSE(abs_risk.evaluate_pnl(-700.0, 100000.0));
    EXPECT_TRUE(abs_risk.is_kill_switch_tripped());
    const auto blocked = abs_risk.check_and_reserve(limit_order("k1", "AAPL", "BUY", 1, 100.0), 100.0, {}, {});
    EXPECT_FALSE(blocked.has_value());
    EXPECT_NE(blocked.error().find("kill-switch"), std::string::npos);

    // Percentage drawdown (5% of $5000 = $250, below $500 absolute limit)
    Config pct_cfg = trading_config();
    pct_cfg.risk.max_daily_drawdown = 5000.0;
    pct_cfg.risk.max_daily_drawdown_pct = 0.05;
    RiskEngine pct_risk(pct_cfg);
    EXPECT_FALSE(pct_risk.evaluate_pnl(-249.0, 5000.0));
    EXPECT_TRUE(pct_risk.evaluate_pnl(-250.0, 5000.0));
    EXPECT_TRUE(pct_risk.is_kill_switch_tripped());
}

TEST(RiskEngineTest, ValidatesBracketPriceOrdering) {
    RiskEngine risk(trading_config());

    auto bad_tp = limit_order("b1", "AAPL", "BUY", 10, 100.0);
    bad_tp.take_profit_price = 99.0;
    EXPECT_FALSE(risk.check_and_reserve(bad_tp, 100.0, {}, {}).has_value());

    auto bad_sl = limit_order("b2", "AAPL", "BUY", 10, 100.0);
    bad_sl.stop_loss_price = 101.0;
    EXPECT_FALSE(risk.check_and_reserve(bad_sl, 100.0, {}, {}).has_value());

    auto sell_ok = limit_order("b3", "AAPL", "SELL", 10, 100.0);
    sell_ok.take_profit_price = 90.0;
    sell_ok.stop_loss_price = 110.0;
    EXPECT_TRUE(risk.check_and_reserve(sell_ok, 100.0, {}, {}).has_value());
}
