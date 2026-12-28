#include "strategy/backtest.hpp"
#include "strategy/execution/rebalancer.hpp"
#include "strategy/kalman.hpp"
#include "strategy/models/kalman.hpp"
#include "strategy/models/kalman_ensemble.hpp"
#include "strategy/models/volatility.hpp"
#include "strategy/portfolio/allocator.hpp"
#include "strategy/portfolio/drawdown.hpp"
#include "strategy/registry.hpp"
#include "strategy/strategies/adaptive_trend.hpp"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <cmath>
#include <limits>
#include <random>
#include <vector>

using nlohmann::json;
using namespace strategy;

namespace {

BarData make_bar(int idx, double open, double high, double low, double close) {
    return BarData{
        .time = "2026-01-" + std::to_string(100 + idx),
        .open = open,
        .high = high,
        .low = low,
        .close = close,
        .volume = 100000.0,
        .count = 100,
        .wap = (high + low + close) / 3.0,
    };
}

} // namespace

TEST(AdaptiveKalmanFilterTest, TracksTrendPreservesPsdAndDetectsShock) {
    models::AdaptiveKalmanConfig cfg{};
    cfg.trend_decay = 0.99;
    cfg.adaptive_noise = true;
    cfg.level_process_noise = 1.0;
    cfg.velocity_process_noise = 5e-4;
    cfg.measurement_noise_scale = 0.05;
    cfg.shock_z_threshold = 4.0;
    cfg.min_updates = 10;
    ASSERT_TRUE(cfg.validate().has_value());

    models::AdaptiveKalmanFilter kf(cfg);
    models::EwmaVolatility vol(models::VolatilityConfig{
        .decay = 0.94,
        .bars_per_year = 252.0,
        .min_samples = 10,
    });

    // Rejects non-finite inputs cleanly without corrupting state.
    EXPECT_FALSE(kf.update(std::numeric_limits<double>::quiet_NaN()).has_value());
    EXPECT_FALSE(kf.update(5.0, -0.01).has_value());
    EXPECT_FALSE(kf.update(5.0, 1e-4, -0.001).has_value());

    std::mt19937 rng(7);
    std::normal_distribution<double> noise(0.0, 0.008);
    double log_p = std::log(100.0);

    models::KalmanEstimate last{};
    for (int i = 0; i < 120; ++i) {
        log_p += 0.002 + noise(rng);
        const double price = std::exp(log_p);
        const auto prior_var = vol.has_variance() ? std::optional<double>{vol.bar_variance()} : std::nullopt;
        auto res = kf.update(log_p, prior_var);
        ASSERT_TRUE(res.has_value()) << res.error();
        last = *res;
        ASSERT_TRUE(vol.update(price).has_value());

        // Covariance stays PSD and respects Cauchy-Schwarz on every update.
        EXPECT_GT(last.level_variance, 0.0);
        EXPECT_GT(last.velocity_variance, 0.0);
        EXPECT_LE(
            std::abs(last.level_velocity_covariance),
            std::sqrt(last.level_variance * last.velocity_variance) * (1.0 + 1e-12));
    }

    EXPECT_TRUE(last.ready);
    EXPECT_GT(last.velocity, 0.0);
    EXPECT_GT(last.trend_score, 0.0);
    EXPECT_NEAR(last.filtered_price, std::exp(log_p), std::exp(log_p) * 0.02);

    // Inject a 10-sigma price shock and confirm normalized innovation triggers shock flag.
    const double shock_log_p = log_p - 0.12;
    auto shock_res = kf.update(shock_log_p, vol.bar_variance());
    ASSERT_TRUE(shock_res.has_value());
    EXPECT_TRUE(shock_res->shock_detected);
    EXPECT_LT(shock_res->normalized_innovation, -4.0);

    // Bid-ask spread noise must raise R_t when supplied.
    models::AdaptiveKalmanFilter kf_a(cfg);
    models::AdaptiveKalmanFilter kf_b(cfg);
    ASSERT_TRUE(kf_a.update(5.0, 1e-4, 0.0).has_value());
    ASSERT_TRUE(kf_b.update(5.0, 1e-4, 0.02).has_value());
    EXPECT_GT(kf_b.last_estimate().measurement_noise, kf_a.last_estimate().measurement_noise);
}

TEST(AllocatorAndDrawdownTest, MatchesSpecifiedFormulaTableAndRecoveryPolicy) {
    portfolio::AllocationConfig cfg{};
    cfg.target_volatility = 0.10;
    cfg.volatility_floor = 0.05;
    cfg.max_weight = 1.0;
    cfg.max_drawdown = 0.10;
    cfg.signal_scale = 2.0;
    cfg.allow_short = false;
    ASSERT_TRUE(cfg.validate().has_value());

    portfolio::Allocator alloc(cfg);

    // Verify tanh(s / k) table from design specification (k = 2.0)
    const double sqrt_v = 1.0;
    EXPECT_NEAR(alloc.evaluate({2.0, sqrt_v, 0.10, 0.0}).signal, std::tanh(1.0), 1e-12);
    EXPECT_NEAR(alloc.evaluate({4.0, sqrt_v, 0.10, 0.0}).signal, std::tanh(2.0), 1e-12);
    EXPECT_NEAR(alloc.evaluate({-2.0, sqrt_v, 0.10, 0.0}).signal, -std::tanh(1.0), 1e-12);

    // Long-only clips negative signals to zero
    EXPECT_DOUBLE_EQ(alloc.target_weight({-2.0, sqrt_v, 0.20, 0.0}), 0.0);

    // Scenario table from section 5 (account held constant, vol floor 5%, target 10%, D_max 10%)
    EXPECT_NEAR(alloc.evaluate_signal(0.95, 0.10, 0.0).target_weight, 0.95, 1e-9);
    EXPECT_NEAR(alloc.evaluate_signal(0.60, 0.15, 0.0).target_weight, 0.40, 1e-9);
    EXPECT_NEAR(alloc.evaluate_signal(0.95, 0.30, 0.0).target_weight, 0.95 * (0.10 / 0.30), 1e-9);
    EXPECT_NEAR(alloc.evaluate_signal(0.15, 0.20, 0.0).target_weight, 0.075, 1e-9);
    EXPECT_NEAR(alloc.evaluate_signal(0.95, 0.10, 0.05).target_weight, 0.2375, 1e-9);
    EXPECT_DOUBLE_EQ(alloc.evaluate_signal(0.95, 0.10, 0.10).target_weight, 0.0);

    // Non-finite input produces zero weight safely
    EXPECT_DOUBLE_EQ(alloc.target_weight({std::numeric_limits<double>::infinity(), 1.0, 0.10, 0.0}), 0.0);

    // DrawdownTracker: quadratic scaling, cashflow adjustment, halt, cooldown & recovery ramp
    portfolio::DrawdownConfig dd_cfg{};
    dd_cfg.max_drawdown = 0.10;
    dd_cfg.halt_at_max_drawdown = true;
    dd_cfg.cooldown_bars = 2;
    dd_cfg.recovery_risk_scale = 0.50;
    dd_cfg.recovery_ramp_bars = 2;
    ASSERT_TRUE(dd_cfg.validate().has_value());

    portfolio::DrawdownTracker dd(dd_cfg);
    ASSERT_NEAR(dd.update(100000.0)->risk_multiplier, 1.0, 1e-12);
    ASSERT_NEAR(dd.update(95000.0)->risk_multiplier, 0.25, 1e-12);

    // Deposit +10k adjusts peaks upward so a deposit is not treated as gain/recovery
    dd.adjust_for_cashflow(10000.0);
    EXPECT_NEAR(dd.update(105000.0)->drawdown, 5000.0 / 110000.0, 1e-12);

    // Hit max drawdown -> halts at 0.0
    auto halt = dd.update(99000.0);
    ASSERT_TRUE(halt->halted);
    EXPECT_DOUBLE_EQ(halt->risk_multiplier, 0.0);

    // Bar 1 of cooldown stays halted
    auto cd1 = dd.update(99500.0);
    ASSERT_TRUE(cd1->halted);
    EXPECT_DOUBLE_EQ(cd1->risk_multiplier, 0.0);

    // Bar 2 clears halt at recovery_risk_scale (0.50) while preserving true all-time drawdown
    auto rec = dd.update(99000.0);
    EXPECT_FALSE(rec->halted);
    EXPECT_NEAR(rec->risk_multiplier, 0.50, 1e-12);
    EXPECT_NEAR(rec->drawdown, 11000.0 / 110000.0, 1e-12);
}

TEST(RebalancerTest, EnforcesBandShockGateAndEmergencyBypass) {
    execution::RebalanceConfig cfg{};
    cfg.rebalance_band = 0.025;
    cfg.adjustment_rate = 1.0;
    cfg.min_trade_shares = 1.0;
    cfg.emergency_reduction_ratio = 0.25;
    cfg.shock_suspend_increases = true;
    ASSERT_TRUE(cfg.validate().has_value());

    execution::Rebalancer reb(cfg);

    // Inside 2.5% band -> hold
    const auto hold = reb.plan(100000.0, 500.0, 100.0, 0.51);
    EXPECT_FALSE(hold.should_trade);
    EXPECT_TRUE(hold.blocked_by_band);

    // Outside band -> increase (truncates shares)
    const auto buy = reb.plan(100000.0, 500.0, 100.0, 0.625);
    EXPECT_TRUE(buy.should_trade);
    EXPECT_DOUBLE_EQ(buy.target_shares, 125.0);
    EXPECT_DOUBLE_EQ(buy.delta_shares, 25.0);

    // Shock suspends exposure increase
    const auto shock_block = reb.plan(100000.0, 500.0, 100.0, 0.65, /*shock_detected=*/true);
    EXPECT_FALSE(shock_block.should_trade);
    EXPECT_TRUE(shock_block.blocked_by_shock);

    // Emergency exit bypasses schedule, band, and shock gate
    const auto exit_plan = reb.plan(
        100000.0, 500.0, 100.0, 0.0, /*shock_detected=*/true, /*schedule_allows_trade=*/false);
    EXPECT_TRUE(exit_plan.should_trade);
    EXPECT_TRUE(exit_plan.is_emergency_reduction);
    EXPECT_DOUBLE_EQ(exit_plan.target_shares, 0.0);
    EXPECT_DOUBLE_EQ(exit_plan.delta_shares, -100.0);
}

TEST(AdaptiveTrendStrategyTest, RunsEndToEndInBacktestWithKalmanAndSmaModes) {
    // Smooth uptrend followed by downturn to exercise entry, sizing, and de-risking.
    std::vector<BarData> bars;
    bars.reserve(240);
    double price = 400.0;
    for (int i = 0; i < 240; ++i) {
        const double drift = (i < 150) ? 0.003 : -0.004;
        const double wave = 0.002 * std::sin(static_cast<double>(i) * 0.2);
        const double open = price;
        const double close = open * std::exp(drift + wave);
        bars.push_back(make_bar(i, open, std::max(open, close) * 1.002, std::min(open, close) * 0.998, close));
        price = close;
    }

    auto strat_res = StrategyRegistry::global().create("adaptive_trend", json{
        {"id", "adaptive-spy"},
        {"symbol", "SPY"},
        {"trend_decay", 0.99},
        {"level_process_noise", 1.0},
        {"velocity_process_noise", 1e-4},
        {"measurement_noise_scale", 0.05},
        {"signal_scale", 0.35},
        {"target_volatility", 0.12},
        {"max_drawdown", 0.10},
        {"rebalance_band", 0.03},
        {"rebalance_every_bars", 5},
    });
    ASSERT_TRUE(strat_res.has_value()) << strat_res.error();
    auto* adaptive_ptr = dynamic_cast<AdaptiveTrendStrategy*>(strat_res->get());
    ASSERT_NE(adaptive_ptr, nullptr);

    BacktestConfig bt_cfg{};
    bt_cfg.initial_cash = 100000.0;
    bt_cfg.warmup_bars = 50;
    bt_cfg.bars_per_year = 252.0;

    auto res = run_backtest(*adaptive_ptr, ContractSpec::stock("SPY"), bars, bt_cfg);
    ASSERT_TRUE(res.has_value()) << res.error();
    EXPECT_EQ(res->metrics.traded_bars, 190U);
    EXPECT_GT(res->metrics.total_fills, 0U);
    EXPECT_EQ(adaptive_ptr->history().size(), 240U);

    // Accounting invariant holds on every bar.
    for (const auto& pt : res->equity_curve) {
        EXPECT_NEAR(pt.equity, pt.cash + pt.position * pt.close, 1e-6);
    }

    // Confirm SMA ablation mode also runs through the identical allocator & rebalancer.
    auto sma_res = StrategyRegistry::global().create("adaptive_trend", json{
        {"id", "sma-adaptive-spy"},
        {"symbol", "SPY"},
        {"signal_source", "sma"},
        {"sma_fast_period", 10},
        {"sma_slow_period", 30},
        {"target_volatility", 0.12},
        {"max_drawdown", 0.10},
    });
    ASSERT_TRUE(sma_res.has_value()) << sma_res.error();
    auto bt_sma = run_backtest(std::move(*sma_res), ContractSpec::stock("SPY"), bars, bt_cfg);
    ASSERT_TRUE(bt_sma.has_value()) << bt_sma.error();
    EXPECT_GT(bt_sma->metrics.total_fills, 0U);
}

TEST(KalmanRegressorHygieneTest, ClampsMeasurementNoiseAndRejectsNonFinitePredict) {
    KalmanConfig cfg{};
    cfg.initial_variance = 1.0;
    cfg.measurement_noise = 0.01;
    cfg.min_measurement_noise = 1e-4;
    cfg.max_measurement_noise = 0.05;
    cfg.adaptive_measurement_noise = true;
    cfg.max_abs_weight = std::nullopt;

    KalmanRegressor kf(2, cfg);
    const double bad_feat[2]{1.0, std::numeric_limits<double>::quiet_NaN()};
    EXPECT_FALSE(kf.predict(bad_feat).has_value());

    const double feat[2]{1.0, 0.5};
    for (int i = 0; i < 40; ++i) {
        ASSERT_TRUE(kf.update(feat, 100.0).has_value());
        EXPECT_GE(kf.measurement_noise(), cfg.min_measurement_noise);
        EXPECT_LE(kf.measurement_noise(), cfg.max_measurement_noise);
    }
}

TEST(MultiSpeedEnsembleAndCdfTest, TracksMultiHorizonForecastsAndCdfMappings) {
    models::MultiSpeedKalmanEnsemble ens;
    ASSERT_TRUE(ens.config().validate().has_value());

    double log_p = 5.0;
    models::EnsembleEstimate last{};
    for (int i = 0; i < 80; ++i) {
        log_p += 0.001;
        auto r = ens.update(log_p, 1e-4);
        ASSERT_TRUE(r.has_value());
        last = *r;
    }
    EXPECT_TRUE(last.ready);
    EXPECT_GT(last.fast.velocity, last.medium.velocity);
    EXPECT_GT(last.medium.velocity, last.slow.velocity);
    EXPECT_NEAR(last.trend_score,
                0.20 * last.fast.trend_score + 0.35 * last.medium.trend_score + 0.45 * last.slow.trend_score,
                1e-12);
    EXPECT_DOUBLE_EQ(last.horizon_agreement, 1.0);

    const auto [mu_h, var_h] = ens.forecast_horizon(10.0);
    EXPECT_GT(mu_h, 0.0);
    EXPECT_GT(var_h, 0.0);

    portfolio::AllocationConfig cdf_cfg{};
    cdf_cfg.signal_mapping = portfolio::SignalMapping::GaussianCdf;
    cdf_cfg.signal_bias = 0.0;
    cdf_cfg.use_volatility_targeting = false;
    cdf_cfg.use_drawdown_scaling = false;
    portfolio::Allocator cdf_alloc(cdf_cfg);
    EXPECT_NEAR(cdf_alloc.evaluate_score(0.0, 0.15, 0.0).signal, 0.50, 1e-12);
    EXPECT_NEAR(cdf_alloc.evaluate_score(1.0, 0.15, 0.0).signal, 0.841344746, 1e-7);

    cdf_cfg.signal_mapping = portfolio::SignalMapping::AsymmetricCdf;
    portfolio::Allocator asym_alloc(cdf_cfg);
    EXPECT_DOUBLE_EQ(asym_alloc.evaluate_score(0.0, 0.15, 0.0).signal, 1.0);
    EXPECT_NEAR(asym_alloc.evaluate_score(-1.0, 0.15, 0.0).signal, 0.317310508, 1e-7);

    // Strategy config parsing supports ensemble + dual volatility + cdf mapping
    auto strat = StrategyRegistry::global().create("adaptive_trend", json{
        {"id", "ens-spy"},
        {"symbol", "SPY"},
        {"use_ensemble", true},
        {"use_dual_volatility", true},
        {"fast_volatility_decay", 0.90},
        {"shock_cooldown_bars", 5},
        {"signal_mapping", "cdf"},
        {"signal_bias", 0.25},
        {"target_volatility", 0.12},
        {"rebalance_every_bars", 10},
    });
    ASSERT_TRUE(strat.has_value()) << strat.error();
}
