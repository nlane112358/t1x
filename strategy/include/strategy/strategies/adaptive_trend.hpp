#pragma once

#include "strategy/execution/rebalancer.hpp"
#include "strategy/models/kalman.hpp"
#include "strategy/models/kalman_ensemble.hpp"
#include "strategy/models/volatility.hpp"
#include "strategy/portfolio/allocator.hpp"
#include "strategy/portfolio/drawdown.hpp"
#include "strategy/strategy.hpp"
#include "strategy/types.hpp"

#include <nlohmann/json.hpp>

#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace strategy {

enum class AdaptiveSignalSource {
    Kalman,
    Sma,
};

struct AdaptiveTrendConfig {
    std::string instance_id = "adaptive-trend";
    ContractSpec contract = ContractSpec::stock("SPY");
    std::string bar_size = "1 day";
    std::string warmup_duration = "90 D";
    bool use_rth = true;
    double bars_per_year = 252.0;

    AdaptiveSignalSource signal_source = AdaptiveSignalSource::Kalman;
    std::size_t sma_fast_period = 10;
    std::size_t sma_slow_period = 30;

    models::AdaptiveKalmanConfig kalman{};
    models::EnsembleConfig ensemble{};
    bool use_ensemble = false;
    models::VolatilityConfig volatility{};
    bool use_dual_volatility = false;
    double fast_volatility_decay = 0.90;
    std::uint64_t shock_cooldown_bars = 0; // Block increases for N bars after shock
    portfolio::DrawdownConfig drawdown{};
    portfolio::AllocationConfig allocation{};
    execution::RebalanceConfig rebalance{};

    std::size_t rebalance_every_bars = 1; // 1 = evaluate daily; 5 = weekly on daily bars
    std::optional<double> fixed_position_qty{}; // If set (and vol/dd disabled), scales fixed shares by signal
    bool use_quote_spread_noise = true;
    OrderType order_type = OrderType::Market;
    double limit_slippage_bps = 5.0;
    bool record_history = true;

    [[nodiscard]] Result<void> validate() const;
};

struct AdaptiveTrendSnapshot {
    std::string time{};
    double close = 0.0;
    double filtered_price = 0.0;
    double velocity = 0.0;
    double velocity_std = 0.0;
    double trend_score = 0.0;
    double signal = 0.0;
    double innovation = 0.0;
    double innovation_variance = 0.0;
    double normalized_innovation = 0.0;
    double norm_innovation_ewma = 0.0;
    double nis_ewma = 1.0;
    double process_noise_level = 0.0;
    double process_noise_velocity = 0.0;
    double measurement_noise = 0.0;
    double bar_volatility = 0.0;
    double annual_volatility = 0.0;
    double equity = 0.0;
    double drawdown = 0.0;
    double effective_drawdown = 0.0;
    double drawdown_multiplier = 1.0;
    double vol_scale = 1.0;
    double target_weight = 0.0;
    double current_weight = 0.0;
    double desired_weight = 0.0;
    double current_shares = 0.0;
    double target_shares = 0.0;
    double delta_shares = 0.0;
    bool shock_detected = false;
    bool halted = false;
    bool blocked_by_shock = false;
    bool blocked_by_band = false;
    bool blocked_by_schedule = false;
    bool is_emergency_reduction = false;
    bool traded = false;
    bool is_warmup = false;
};

// Orchestrates five single-responsibility components:
//   1. models::AdaptiveKalmanFilter  (log-price trend & uncertainty estimation + shock Z_t)
//   2. models::EwmaVolatility        (causal log-return volatility estimation)
//   3. portfolio::DrawdownTracker    (HWM tracking, continuous scaling, halt & recovery)
//   4. portfolio::Allocator          (bounded signal * vol targeting * drawdown budget)
//   5. execution::Rebalancer         (no-trade band, schedule, shock gate, emergency bypass)
class AdaptiveTrendStrategy final : public Strategy {
public:
    explicit AdaptiveTrendStrategy(AdaptiveTrendConfig config);

    [[nodiscard]] static Result<AdaptiveTrendConfig> parse_config(const nlohmann::json& j);
    [[nodiscard]] static Result<std::unique_ptr<Strategy>> from_json_config(const nlohmann::json& j);

    [[nodiscard]] std::string_view id() const noexcept override { return config_.instance_id; }
    [[nodiscard]] SubscriptionPlan subscriptions() const override;

    void on_warmup_bars(
        StrategyContext& ctx,
        const ContractSpec& contract,
        std::span<const BarData> bars) override;

    void on_bar(StrategyContext& ctx, const BarEvent& event) override;

    [[nodiscard]] const AdaptiveTrendConfig& config() const noexcept { return config_; }
    [[nodiscard]] const models::AdaptiveKalmanFilter& filter() const noexcept { return model_; }
    [[nodiscard]] const models::EwmaVolatility& volatility() const noexcept { return volatility_; }
    [[nodiscard]] const portfolio::DrawdownTracker& drawdown() const noexcept { return drawdown_; }
    [[nodiscard]] const portfolio::Allocator& allocator() const noexcept { return allocator_; }
    [[nodiscard]] const execution::Rebalancer& rebalancer() const noexcept { return rebalancer_; }
    [[nodiscard]] const std::vector<AdaptiveTrendSnapshot>& history() const noexcept { return history_; }
    void clear_history() noexcept { history_.clear(); }

private:
    void step_bar(StrategyContext& ctx, const BarData& bar, bool allow_trading);
    [[nodiscard]] std::optional<double> compute_sma_signal() const noexcept;
    [[nodiscard]] std::optional<double> quote_spread_rel(const StrategyContext& ctx) const noexcept;

    AdaptiveTrendConfig config_;
    models::AdaptiveKalmanFilter model_;
    models::MultiSpeedKalmanEnsemble ensemble_;
    models::EwmaVolatility volatility_;
    models::EwmaVolatility fast_volatility_;
    portfolio::DrawdownTracker drawdown_;
    portfolio::Allocator allocator_;
    execution::Rebalancer rebalancer_;

    std::deque<double> sma_closes_{};
    std::optional<std::string> last_bar_time_{};
    std::size_t trading_bar_index_ = 0;
    std::uint64_t shock_cooldown_remaining_ = 0;
    std::vector<AdaptiveTrendSnapshot> history_{};
};

} // namespace strategy
