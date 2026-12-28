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

struct BayesianMomentumStrategyConfig {
    std::string instance_id = "bayesian-momentum";
    ContractSpec contract = ContractSpec::stock("SPY");
    std::string bar_size = "1 day";
    std::string warmup_duration = "90 D";
    bool use_rth = true;
    double bars_per_year = 252.0;

    models::BayesianMomentumConfig momentum{};
    double volatility_half_life = 60.0;
    std::optional<double> volatility_decay_override{};
    std::uint64_t min_volatility_samples = 15;
    double min_return_variance = 1e-10;
    double max_return_variance = 1.0;

    models::ConvictionSizing sizing = models::ConvictionSizing::Posterior;
    double posterior_gain = 2.0; // 2.0 => exact posterior probability p = (1 + m) / 2
    bool use_volatility_targeting = false;
    double target_volatility = 0.15;
    double volatility_floor = 0.05;
    double max_weight = 1.0;
    bool allow_short = false;

    // Optional Schmitt-trigger hysteresis on conviction (long-only gating when both are set).
    std::optional<double> entry_conviction{};
    std::optional<double> exit_conviction{};

    std::size_t rebalance_every_bars = 1;
    double jsd_threshold = 0.02; // Bits; D_JS(actual, target) > threshold triggers rebalance
    double min_trade_shares = 1.0;
    bool bypass_jsd_on_exit = true;
    double emergency_exit_conviction = 0.25; // Only bypass JSD on exit when m <= -threshold

    OrderType order_type = OrderType::Market;
    double limit_slippage_bps = 5.0;
    bool record_history = true;

    [[nodiscard]] double effective_volatility_decay() const noexcept {
        if (volatility_decay_override.has_value()) {
            return *volatility_decay_override;
        }
        return std::exp2(-1.0 / volatility_half_life);
    }

    [[nodiscard]] Result<void> validate() const;
};

struct BayesianMomentumSnapshot {
    std::string time{};
    double close = 0.0;
    double log_return = 0.0;
    double z_score = 0.0;
    double evidence = 0.0;
    double conviction = 0.0;
    double entropy_bits = 1.0;
    double information_gain_bits = 0.0;
    double bar_volatility = 0.0;
    double annual_volatility = 0.0;
    double vol_scale = 1.0;
    double target_weight = 0.0;
    double current_weight = 0.0;
    double jsd_bits = 0.0;
    double equity = 0.0;
    double current_shares = 0.0;
    double target_shares = 0.0;
    double delta_shares = 0.0;
    bool is_exit_to_flat = false;
    bool traded = false;
    bool is_warmup = false;
};

// Single-asset strategy combining:
//   1. models::BayesianMomentum  (exact 1-state hyperbolic Bayesian Markov filter)
//   2. models::EwmaVolatility    (strictly causal prior log-return volatility)
//   3. Conviction sizing         (Linear, Quadratic, or Information-based 1 - H(m))
//   4. Entropy-triggered execution (Jensen-Shannon divergence D_JS(w, w*) > threshold)
class BayesianMomentumStrategy final : public Strategy {
public:
    explicit BayesianMomentumStrategy(BayesianMomentumStrategyConfig config);

    [[nodiscard]] static Result<BayesianMomentumStrategyConfig> parse_config(
        const nlohmann::json& j);
    [[nodiscard]] static Result<std::unique_ptr<Strategy>> from_json_config(
        const nlohmann::json& j);

    [[nodiscard]] std::string_view id() const noexcept override { return config_.instance_id; }
    [[nodiscard]] SubscriptionPlan subscriptions() const override;

    void on_warmup_bars(
        StrategyContext& ctx,
        const ContractSpec& contract,
        std::span<const BarData> bars) override;

    void on_bar(StrategyContext& ctx, const BarEvent& event) override;

    [[nodiscard]] const BayesianMomentumStrategyConfig& config() const noexcept { return config_; }
    [[nodiscard]] const models::BayesianMomentum& model() const noexcept { return model_; }
    [[nodiscard]] const models::EwmaVolatility& volatility() const noexcept { return volatility_; }
    [[nodiscard]] const std::vector<BayesianMomentumSnapshot>& history() const noexcept {
        return history_;
    }
    void clear_history() noexcept { history_.clear(); }

private:
    void step_bar(StrategyContext& ctx, const BarData& bar, bool allow_trading);

    BayesianMomentumStrategyConfig config_;
    models::BayesianMomentum model_;
    models::EwmaVolatility volatility_;
    std::optional<double> prev_close_{};
    std::optional<std::string> last_bar_time_{};
    bool hysteresis_active_ = false;
    std::size_t trading_bar_index_ = 0;
    std::vector<BayesianMomentumSnapshot> history_{};
};

} // namespace strategy
