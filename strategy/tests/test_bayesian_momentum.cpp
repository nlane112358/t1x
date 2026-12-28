#include "strategy/backtest.hpp"
#include "strategy/models/bayesian_momentum.hpp"
#include "strategy/portfolio/bayesian_allocator.hpp"
#include "strategy/registry.hpp"
#include "strategy/strategies/bayesian_momentum.hpp"
#include "strategy/strategies/vol_managed_reversion.hpp"

#include <gtest/gtest.h>

#include <cmath>
#include <random>
#include <string>
#include <vector>

namespace {

using namespace strategy;
using namespace strategy::models;
using namespace strategy::portfolio;

std::vector<BarData> make_trending_bars(std::size_t n = 220) {
    std::vector<BarData> bars;
    bars.reserve(n);
    double price = 400.0;
    for (std::size_t i = 0; i < n; ++i) {
        const double drift = (i < n / 2) ? 0.0028 : -0.0022;
        const double wave = 0.0035 * std::sin(static_cast<double>(i) * 0.27);
        const double op = price;
        const double cl = op * std::exp(drift + wave);
        const double hi = std::max(op, cl) * 1.003;
        const double lo = std::min(op, cl) * 0.997;
        bars.push_back(BarData{
            .time = "2026-01-" + std::to_string(1000 + i),
            .open = op,
            .high = hi,
            .low = lo,
            .close = cl,
            .volume = 100000.0,
            .count = 100,
            .wap = 0.5 * (op + cl),
        });
        price = cl;
    }
    return bars;
}

TEST(BayesianMomentumTest, EquivalenceWithTwoStateMarkovFilterOver10kObservations) {
    constexpr double kHalfLife = 15.0;
    constexpr double kBeta = 0.20;
    const double rho = std::exp2(-1.0 / kHalfLife);
    const double lambda = 0.5 * (1.0 - rho); // Symmetric transition probability

    BayesianMomentum filter(BayesianMomentumConfig{
        .half_life = kHalfLife,
        .sensitivity = kBeta,
        .evidence_model = EvidenceModel::Gaussian,
    });

    double p_bull = 0.5;
    std::mt19937_64 rng(42);
    std::normal_distribution<double> dist(0.0, 1.5);

    double max_diff = 0.0;
    for (int t = 0; t < 10000; ++t) {
        const double z = dist(rng);

        // Exact symmetric two-state Markov filter:
        //   P(s_t=+1 | F_{t-1}) = (1 - lambda) p_{t-1} + lambda (1 - p_{t-1})
        //   Likelihood ratio for N(±beta, 1): exp(+beta z) / exp(-beta z) = exp(2 beta z)
        const double prior_bull = (1.0 - lambda) * p_bull + lambda * (1.0 - p_bull);
        const double prior_bear = 1.0 - prior_bull;
        const double log_l_bull = kBeta * z;
        const double log_l_bear = -kBeta * z;
        const double max_ll = std::max(log_l_bull, log_l_bear);
        const double num = prior_bull * std::exp(log_l_bull - max_ll);
        const double den = num + prior_bear * std::exp(log_l_bear - max_ll);
        p_bull = num / den;
        const double m_markov = 2.0 * p_bull - 1.0;

        const double m_hyp = filter.update(z);
        max_diff = std::max(max_diff, std::abs(m_hyp - m_markov));
    }

    EXPECT_LT(max_diff, 1e-13);
}

TEST(BayesianMomentumTest, HyperbolicAdditionTableAndGroupAxioms) {
    EXPECT_DOUBLE_EQ(hyperbolic_add(0.0, 0.5), 0.5);
    EXPECT_NEAR(hyperbolic_add(0.5, 0.5), 0.8, 1e-12);
    EXPECT_NEAR(hyperbolic_add(0.8, 0.5), 1.3 / 1.4, 1e-12);
    EXPECT_NEAR(hyperbolic_add(0.8, -0.5), 0.5, 1e-12);
    EXPECT_NEAR(hyperbolic_add(0.8, -0.8), 0.0, 1e-12);
    EXPECT_NEAR(hyperbolic_add(0.8, -0.9), -0.1 / 0.28, 1e-12);

    // Commutativity and associativity
    const double a = 0.37;
    const double b = -0.52;
    const double c = 0.61;
    EXPECT_NEAR(hyperbolic_add(a, b), hyperbolic_add(b, a), 1e-14);
    EXPECT_NEAR(
        hyperbolic_add(hyperbolic_add(a, b), c),
        hyperbolic_add(a, hyperbolic_add(b, c)),
        1e-14);
    EXPECT_NEAR(hyperbolic_add(a, -a), 0.0, 1e-14);
}

TEST(BayesianMomentumTest, HalfLifeDecayTableAndExactHalving) {
    EXPECT_NEAR(BayesianMomentum::compute_persistence(2.0), 0.7071067811865476, 1e-12);
    EXPECT_NEAR(BayesianMomentum::compute_persistence(5.0), 0.8705505632961241, 1e-12);
    EXPECT_NEAR(BayesianMomentum::compute_persistence(10.0), 0.9330329915368074, 1e-12);
    EXPECT_NEAR(BayesianMomentum::compute_persistence(20.0), 0.9659363289248456, 1e-12);
    EXPECT_NEAR(BayesianMomentum::compute_persistence(50.0), 0.9862327044933591, 1e-12);
    EXPECT_NEAR(BayesianMomentum::compute_persistence(100.0), 0.9930924954370359, 1e-12);

    BayesianMomentum filter(BayesianMomentumConfig{.half_life = 10.0, .sensitivity = 0.2});
    const double m0 = filter.update(2.0);
    for (int i = 0; i < 10; ++i) {
        (void)filter.update(0.0);
    }
    EXPECT_NEAR(filter.state(), 0.5 * m0, 1e-12);
}

TEST(BayesianMomentumTest, StudentTEvidenceDampsExtremeOutliers) {
    BayesianMomentum gauss(BayesianMomentumConfig{
        .half_life = 10.0,
        .sensitivity = 0.20,
        .evidence_model = EvidenceModel::Gaussian,
    });
    BayesianMomentum student(BayesianMomentumConfig{
        .half_life = 10.0,
        .sensitivity = 0.20,
        .evidence_model = EvidenceModel::StudentT,
        .student_t_df = 5.0,
    });

    EXPECT_GT(gauss.evidence(20.0), gauss.evidence(2.0));
    EXPECT_LT(student.evidence(20.0), student.evidence(2.0));
    EXPECT_NEAR(student.evidence(-3.0), -student.evidence(3.0), 1e-14);
}

TEST(BayesianMomentumTest, InformationGainAndJsdMatchSpecificationTables) {
    EXPECT_NEAR(information_gain_bits(0.00), 0.0, 1e-12);
    EXPECT_NEAR(information_gain_bits(0.20), 0.029, 0.001);
    EXPECT_NEAR(information_gain_bits(0.40), 0.119, 0.001);
    EXPECT_NEAR(information_gain_bits(0.60), 0.278, 0.001);
    EXPECT_NEAR(information_gain_bits(0.80), 0.531, 0.001);
    EXPECT_NEAR(information_gain_bits(0.90), 0.714, 0.001);
    EXPECT_NEAR(information_gain_bits(1.00), 1.0, 1e-12);

    EXPECT_NEAR(two_asset_jsd_bits(0.0, 0.005), 0.00250, 1e-4);
    EXPECT_NEAR(two_asset_jsd_bits(0.0, 0.010), 0.00502, 1e-4);
    EXPECT_NEAR(two_asset_jsd_bits(0.0, 0.020), 0.01007, 1e-4);
    EXPECT_NEAR(two_asset_jsd_bits(0.0, 0.050), 0.02546, 1e-4);

    EXPECT_FALSE(should_rebalance_jsd(std::vector<double>{0.0}, std::vector<double>{0.005}, 0.005));
    EXPECT_TRUE(should_rebalance_jsd(std::vector<double>{0.0}, std::vector<double>{0.010}, 0.005));
}

TEST(BayesianMomentumTest, MultiAssetAllocatorWithBudgetAndVolCap) {
    // All negative -> all cash
    const std::vector<double> neg_states{-0.2, -0.5};
    const std::vector<double> vols2{0.15, 0.20};
    const std::vector<double> cov2{0.0225, 0.0, 0.0, 0.04};
    const auto cash_w = allocate_bayesian_portfolio(neg_states, vols2, cov2, 0.15, true);
    EXPECT_DOUBLE_EQ(cash_w[0], 0.0);
    EXPECT_DOUBLE_EQ(cash_w[1], 0.0);

    // 6-asset example with conviction budget (non-binding vol cap)
    const std::vector<double> states{0.85, 0.65, 0.40, -0.30, 0.20, -0.60};
    const std::vector<double> vols{0.18, 0.16, 0.15, 0.14, 0.22, 0.08};
    std::vector<double> cov(36, 0.0);
    for (std::size_t i = 0; i < 6; ++i) cov[i * 6 + i] = vols[i] * vols[i];

    const auto w = allocate_bayesian_portfolio(states, vols, cov, 0.50, true);
    EXPECT_DOUBLE_EQ(w[3], 0.0);
    EXPECT_DOUBLE_EQ(w[5], 0.0);
    const double gross = w[0] + w[1] + w[2] + w[3] + w[4] + w[5];
    EXPECT_NEAR(gross, 0.85, 1e-12); // budget B_t = max(s_i) = 0.85 -> 15% cash
    EXPECT_NEAR(w[0], 0.325, 0.002);
    EXPECT_NEAR(w[1], 0.279, 0.002);
    EXPECT_NEAR(w[2], 0.183, 0.002);
    EXPECT_NEAR(w[4], 0.063, 0.002);

    // Binding vol cap reduces gross exposure below budget
    const auto w_capped = allocate_bayesian_portfolio(states, vols, cov, 0.05, true);
    double port_var = 0.0;
    for (std::size_t i = 0; i < 6; ++i) port_var += w_capped[i] * w_capped[i] * cov[i * 6 + i];
    EXPECT_NEAR(std::sqrt(port_var), 0.05, 1e-9);
    EXPECT_LT(w_capped[0] + w_capped[1] + w_capped[2] + w_capped[4], 0.85);
}

TEST(BayesianMomentumTest, StrategyRegistryAndZeroLookaheadBacktest) {
    ASSERT_TRUE(StrategyRegistry::global().contains("bayesian_momentum"));
    auto created = StrategyRegistry::global().create(
        "bayesian_momentum",
        nlohmann::json{
            {"id", "bayes-spy"},
            {"symbol", "SPY"},
            {"half_life", 10.0},
            {"sensitivity", 0.20},
            {"evidence_model", "student_t"},
            {"student_t_df", 5.0},
            {"sizing", "linear"},
            {"jsd_threshold", 0.005},
            {"volatility_half_life", 20.0},
            {"min_volatility_samples", 15},
        });
    ASSERT_TRUE(created.has_value()) << created.error();

    auto* strat = dynamic_cast<BayesianMomentumStrategy*>(created->get());
    ASSERT_NE(strat, nullptr);

    const auto bars = make_trending_bars(200);
    BacktestConfig cfg{};
    cfg.initial_cash = 100000.0;
    cfg.warmup_bars = 40;
    cfg.bars_per_year = 252.0;

    const auto res = run_backtest(*strat, ContractSpec::stock("SPY"), bars, cfg);
    ASSERT_TRUE(res.has_value()) << res.error();
    EXPECT_EQ(res->metrics.traded_bars, 160u);
    EXPECT_GT(res->metrics.total_fills, 0u);
    EXPECT_EQ(strat->history().size(), 200u);

    // Conviction stays strictly bounded in (-1, 1) throughout.
    for (const auto& snap : strat->history()) {
        EXPECT_GT(snap.conviction, -1.0);
        EXPECT_LT(snap.conviction, 1.0);
        EXPECT_GE(snap.entropy_bits, 0.0);
        EXPECT_LE(snap.entropy_bits, 1.0);
    }
}

TEST(BayesianMomentumTest, PosteriorSizingVolatilityFloorAndHysteresis) {
    // Exact posterior probability p = (1 + m) / 2 at gain = 2.0 (smooth at m = 0)
    EXPECT_DOUBLE_EQ(conviction_to_sizing(0.0, ConvictionSizing::Posterior), 0.5);
    EXPECT_NEAR(conviction_to_sizing(0.5, ConvictionSizing::Posterior), 0.75, 1e-12);
    EXPECT_NEAR(conviction_to_sizing(-0.5, ConvictionSizing::Posterior), 0.25, 1e-12);
    EXPECT_NEAR(conviction_to_sizing(0.5, ConvictionSizing::Posterior, true), 0.5, 1e-12);
    EXPECT_GT(
        conviction_to_sizing(0.5, ConvictionSizing::Posterior, false, 4.0),
        conviction_to_sizing(0.5, ConvictionSizing::Posterior, false, 2.0));

    // Default volatility_floor=0.05 prevents ultra-low-vol cash proxies from dominating
    const std::vector<double> states{0.5, 0.5};
    const std::vector<double> vols{0.01, 0.20}; // cash-like asset vs equity
    const std::vector<double> cov{0.0001, 0.0, 0.0, 0.04};
    const auto w_floor = allocate_bayesian_portfolio(states, vols, cov, 0.15, false);
    EXPECT_NEAR(w_floor[0], 0.80, 1e-9); // (1/0.05) / (1/0.05 + 1/0.20) = 20 / 25 = 0.80
    EXPECT_NEAR(w_floor[1], 0.20, 1e-9);

    // Hysteresis and emergency_exit_conviction config validation
    auto bad_hyst = BayesianMomentumStrategy::parse_config(
        nlohmann::json{{"entry_conviction", 0.2}});
    EXPECT_FALSE(bad_hyst.has_value());

    auto bad_order = BayesianMomentumStrategy::parse_config(
        nlohmann::json{{"entry_conviction", 0.1}, {"exit_conviction", 0.2}});
    EXPECT_FALSE(bad_order.has_value());

    auto good_post = BayesianMomentumStrategy::parse_config(nlohmann::json{
        {"id", "post-spy"},
        {"symbol", "SPY"},
        {"sizing", "posterior"},
        {"posterior_gain", 2.0},
        {"entry_conviction", 0.20},
        {"exit_conviction", -0.20},
        {"rebalance_every_bars", 5},
    });
    ASSERT_TRUE(good_post.has_value()) << good_post.error();
    EXPECT_EQ(good_post->sizing, ConvictionSizing::Posterior);
    EXPECT_EQ(good_post->rebalance_every_bars, 5u);
}

TEST(BayesianMomentumTest, LeveredAllocatorLongShortAndVolManagedReversion) {
    // Levered long-only allocator targets 18% volatility when max_leverage allows
    const std::vector<double> states{0.5, 0.5};
    const std::vector<double> vols{0.10, 0.10};
    const std::vector<double> cov{0.01, 0.0, 0.0, 0.01};
    const auto w_lev = allocate_bayesian_portfolio(states, vols, cov, 0.18, false, 0.05, 3.0);
    const double gross = w_lev[0] + w_lev[1];
    const double port_vol = std::sqrt(w_lev[0] * w_lev[0] * 0.01 + w_lev[1] * w_lev[1] * 0.01);
    EXPECT_GT(gross, 1.0);
    EXPECT_LE(gross, 3.0 + 1e-12);
    EXPECT_NEAR(port_vol, 0.18, 1e-9);

    // Long/short signed allocator respects opposite signs, vol target, and gross cap
    const std::vector<double> ls_states{0.6, -0.6};
    const auto w_ls = allocate_bayesian_long_short(ls_states, vols, cov, 0.18, false, 0.05, 3.0);
    EXPECT_GT(w_ls[0], 0.0);
    EXPECT_LT(w_ls[1], 0.0);
    EXPECT_NEAR(w_ls[0], -w_ls[1], 1e-12);
    EXPECT_NEAR(
        std::sqrt(w_ls[0] * w_ls[0] * 0.01 + w_ls[1] * w_ls[1] * 0.01),
        0.18,
        1e-9);

    // Levered JSD stays well-defined when gross > 1.0
    EXPECT_FALSE(should_rebalance_jsd(w_lev, w_lev, 0.005, 3.0));
    EXPECT_TRUE(should_rebalance_jsd(std::vector<double>{0.0, 0.0}, w_lev, 0.005, 3.0));

    // VolatilityManagedReversionStrategy registered & runs end-to-end with leverage
    ASSERT_TRUE(StrategyRegistry::global().contains("vol_managed_reversion"));
    auto created = StrategyRegistry::global().create(
        "vol_managed_reversion",
        nlohmann::json{
            {"id", "vmr-spy"},
            {"symbol", "SPY"},
            {"fast_half_life", 3.0},
            {"fast_sensitivity", 0.30},
            {"evidence_model", "student_t"},
            {"student_t_df", 5.0},
            {"base_weight", 0.85},
            {"reversion_gain", 1.5},
            {"entry_oversold", 0.20},
            {"target_volatility", 0.18},
            {"max_weight", 2.0},
            {"rebalance_band", 0.05},
        });
    ASSERT_TRUE(created.has_value()) << created.error();
    auto* strat = dynamic_cast<VolatilityManagedReversionStrategy*>(created->get());
    ASSERT_NE(strat, nullptr);

    const auto bars = make_trending_bars(200);
    BacktestConfig cfg{};
    cfg.initial_cash = 100000.0;
    cfg.warmup_bars = 40;
    cfg.bars_per_year = 252.0;

    const auto res = run_backtest(*strat, ContractSpec::stock("SPY"), bars, cfg);
    ASSERT_TRUE(res.has_value()) << res.error();
    EXPECT_EQ(res->metrics.traded_bars, 160u);
    EXPECT_GT(res->metrics.total_fills, 0u);
    for (const auto& snap : strat->history()) {
        EXPECT_GE(snap.target_weight, 0.0);
        EXPECT_LE(snap.target_weight, 2.0 + 1e-12);
    }
}

} // namespace
