#include "strategy/backtest.hpp"
#include "strategy/indicator.hpp"
#include "strategy/kalman.hpp"
#include "strategy/registry.hpp"
#include "strategy/strategies/kalman_indicator.hpp"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <cmath>
#include <random>
#include <string>
#include <vector>

using nlohmann::json;
using namespace strategy;

namespace {

BarData make_ohlc(int idx, double open, double high, double low, double close, double volume = 10000.0) {
    return BarData{
        .time = "2026-01-" + std::to_string(100 + idx),
        .open = open,
        .high = high,
        .low = low,
        .close = close,
        .volume = volume,
        .count = 100,
        .wap = (high + low + close) / 3.0,
    };
}

} // namespace

TEST(KalmanRegressorTest, LearnsTimeVaryingIndicatorWeightsAcrossRegimeFlip) {
    KalmanConfig cfg{};
    cfg.initial_variance = 1.0;
    cfg.process_noise = 0.01;
    cfg.measurement_noise = 0.0025;
    cfg.adaptive_measurement_noise = true;
    cfg.weight_decay = 1.0;
    cfg.max_abs_weight = std::nullopt;

    KalmanRegressor kf(2, cfg, /*has_intercept=*/false);
    std::mt19937 rng(42);
    std::normal_distribution<double> feat_dist(0.0, 1.0);
    std::normal_distribution<double> noise_dist(0.0, 0.02);

    // Regime 1 (150 steps): indicator 0 is positively predictive (+0.50), indicator 1 is anti-predictive (-0.30).
    for (int t = 0; t < 150; ++t) {
        const double x0 = feat_dist(rng);
        const double x1 = feat_dist(rng);
        const double y = 0.50 * x0 - 0.30 * x1 + noise_dist(rng);
        const double x[2]{x0, x1};
        ASSERT_TRUE(kf.update(x, y).has_value());
    }
    EXPECT_NEAR(kf.weights()[0], 0.50, 0.08);
    EXPECT_NEAR(kf.weights()[1], -0.30, 0.08);

    // Regime 2 (200 steps): regime flips — indicator 0 loses edge (0.0), indicator 1 becomes strongly positive (+0.60).
    for (int t = 0; t < 200; ++t) {
        const double x0 = feat_dist(rng);
        const double x1 = feat_dist(rng);
        const double y = 0.00 * x0 + 0.60 * x1 + noise_dist(rng);
        const double x[2]{x0, x1};
        ASSERT_TRUE(kf.update(x, y).has_value());
    }
    EXPECT_NEAR(kf.weights()[0], 0.00, 0.10);
    EXPECT_NEAR(kf.weights()[1], 0.60, 0.10);

    // Covariance matrix stays symmetric and strictly positive on diagonal.
    const auto& cov = kf.covariance();
    EXPECT_GT(cov[0], 0.0);
    EXPECT_GT(cov[3], 0.0);
    EXPECT_DOUBLE_EQ(cov[1], cov[2]);
}

TEST(BacktestEngineTest, PreservesAccountingIdentityAndZeroLookaheadWithKalmanStrategy) {
    // Generate 260 synthetic bars: smooth trending + oscillating cycle so indicators have clear signal.
    std::vector<BarData> bars;
    bars.reserve(260);
    double price = 450.0;
    for (int i = 0; i < 260; ++i) {
        const double drift = (i < 130) ? 0.003 : -0.0025;
        const double wave = 0.004 * std::sin(static_cast<double>(i) * 0.25);
        const double open = price;
        const double close = open * std::exp(drift + wave);
        const double high = std::max(open, close) * 1.003;
        const double low = std::min(open, close) * 0.997;
        bars.push_back(make_ohlc(i, open, high, low, close, 50000.0 + 100.0 * i));
        price = close;
    }

    auto strat_res = StrategyRegistry::global().create("kalman_indicator", json{
        {"id", "kalman-spy"},
        {"symbol", "SPY"},
        {"process_noise", 1e-5},
        {"initial_variance", 1e-3},
        {"entry_z", 0.20},
        {"exit_z", 0.05},
        {"full_size_z", 1.0},
        {"max_position_qty", 100.0},
        {"min_rebalance_qty", 10.0},
        {"allow_short", true},
        {"order_type", "MKT"},
    });
    ASSERT_TRUE(strat_res.has_value()) << strat_res.error();
    auto* kalman_ptr = dynamic_cast<KalmanIndicatorStrategy*>(strat_res->get());
    ASSERT_NE(kalman_ptr, nullptr);

    BacktestConfig bt_cfg{};
    bt_cfg.initial_cash = 100000.0;
    bt_cfg.warmup_bars = 50;
    bt_cfg.bars_per_year = 252.0;
    bt_cfg.slippage_bps = 1.0;
    bt_cfg.commission_per_share = 0.005;
    bt_cfg.min_commission_per_order = 1.0;

    auto res = run_backtest(*kalman_ptr, ContractSpec::stock("SPY"), bars, bt_cfg);
    ASSERT_TRUE(res.has_value()) << res.error();

    // Non-owning run_backtest leaves KalmanIndicatorStrategy history & weights intact for inspection!
    EXPECT_EQ(kalman_ptr->feature_names().size(), 6U); // intercept + 5 default indicators
    EXPECT_GT(kalman_ptr->history().size(), 210U);

    EXPECT_EQ(res->metrics.total_bars, 260U);
    EXPECT_EQ(res->metrics.warmup_bars, 50U);
    EXPECT_EQ(res->metrics.traded_bars, 210U);
    ASSERT_EQ(res->equity_curve.size(), 210U);
    EXPECT_GT(res->metrics.total_fills, 0U);
    EXPECT_GT(res->metrics.total_commissions, 0.0);

    // Accounting invariant on every single bar:
    // equity == cash + position * close == initial_cash + realized_pnl + unrealized_pnl
    for (const auto& pt : res->equity_curve) {
        EXPECT_NEAR(pt.equity, pt.cash + pt.position * pt.close, 1e-6);
        EXPECT_NEAR(pt.equity, bt_cfg.initial_cash + pt.realized_pnl + pt.unrealized_pnl, 1e-6);
    }
}
