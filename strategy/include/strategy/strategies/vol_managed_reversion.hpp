#pragma once

#include "strategy/models/bayesian_momentum.hpp"
#include "strategy/models/volatility.hpp"
#include "strategy/strategy.hpp"
#include "strategy/types.hpp"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace strategy {

struct VolManagedReversionConfig {
    std::string instance_id = "vol-managed-reversion";
    ContractSpec contract = ContractSpec::stock("SPY");
    std::string bar_size = "1 day";
    std::string warmup_duration = "120 D";
    bool use_rth = true;
    double bars_per_year = 252.0;

    // Fast heavy-tail Bayesian filter detecting short-term oversold dislocations.
    models::BayesianMomentumConfig fast_filter{
        .half_life = 3.0,
        .sensitivity = 0.30,
        .evidence_model = models::EvidenceModel::StudentT,
        .student_t_df = 5.0,
    };

    // Causal EWMA volatility estimator driving both z-scores and volatility management.
    double volatility_half_life = 20.0;
    std::uint64_t min_volatility_samples = 20;
    double min_return_variance = 1e-10;
    double max_return_variance = 1.0;

    // Baseline equity exposure boosted during oversold shocks (m_fast < -entry_oversold).
    double base_weight = 0.85;
    double reversion_gain = 1.5;
    double entry_oversold = 0.20;
    double max_signal = 1.5;

    // Volatility-managed leverage overlay (set max_weight = 1.0 for unlevered cash accounts).
    bool use_volatility_targeting = true;
    double target_volatility = 0.18;
    double volatility_floor = 0.05;
    double max_weight = 2.0;

    // Band expressed as a fraction of max_weight: trade when |w* - w| > rebalance_band * max_weight.
    double rebalance_band = 0.05;
    double min_trade_shares = 1.0;

    OrderType order_type = OrderType::Market;
    double limit_slippage_bps = 5.0;
    bool record_history = true;

    [[nodiscard]] double volatility_decay() const noexcept {
        return std::exp2(-1.0 / volatility_half_life);
    }

    [[nodiscard]] Result<void> validate() const;
};

struct VolManagedReversionSnapshot {
    std::string time{};
    double close = 0.0;
    double log_return = 0.0;
    double z_score = 0.0;
    double fast_evidence = 0.0;
    double fast_conviction = 0.0;
    double dip_boost = 0.0;
    double signal = 0.0;
    double bar_volatility = 0.0;
    double annual_volatility = 0.0;
    double vol_scale = 1.0;
    double target_weight = 0.0;
    double current_weight = 0.0;
    double equity = 0.0;
    double current_shares = 0.0;
    double target_shares = 0.0;
    double delta_shares = 0.0;
    bool traded = false;
    bool is_warmup = false;
};

// Volatility-managed equity strategy pairing:
//   1. Causal EWMA volatility targeting (scales down in crashes, levers up in calm regimes)
//   2. Fast Student-t hyperbolic Bayesian filter (boosts exposure on oversold dips while
//      damping extreme crash-shock prints so it avoids blindly max-levering into falling knives)
class VolatilityManagedReversionStrategy final : public Strategy {
public:
    explicit VolatilityManagedReversionStrategy(VolManagedReversionConfig config);

    [[nodiscard]] static Result<VolManagedReversionConfig> parse_config(const nlohmann::json& j);
    [[nodiscard]] static Result<std::unique_ptr<Strategy>> from_json_config(
        const nlohmann::json& j);

    [[nodiscard]] std::string_view id() const noexcept override { return config_.instance_id; }
    [[nodiscard]] SubscriptionPlan subscriptions() const override;

    void on_warmup_bars(
        StrategyContext& ctx,
        const ContractSpec& contract,
        std::span<const BarData> bars) override;

    void on_bar(StrategyContext& ctx, const BarEvent& event) override;

    [[nodiscard]] const VolManagedReversionConfig& config() const noexcept { return config_; }
    [[nodiscard]] const models::BayesianMomentum& fast_filter() const noexcept {
        return fast_filter_;
    }
    [[nodiscard]] const models::EwmaVolatility& volatility() const noexcept { return volatility_; }
    [[nodiscard]] const std::vector<VolManagedReversionSnapshot>& history() const noexcept {
        return history_;
    }
    void clear_history() noexcept { history_.clear(); }

private:
    void step_bar(StrategyContext& ctx, const BarData& bar, bool allow_trading);

    VolManagedReversionConfig config_;
    models::BayesianMomentum fast_filter_;
    models::EwmaVolatility volatility_;
    std::optional<double> prev_close_{};
    std::optional<std::string> last_bar_time_{};
    std::vector<VolManagedReversionSnapshot> history_{};
};

} // namespace strategy
