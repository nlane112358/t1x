#pragma once

#include "strategy/indicator.hpp"
#include "strategy/kalman.hpp"
#include "strategy/strategy.hpp"
#include "strategy/types.hpp"

#include <nlohmann/json.hpp>

#include <cstddef>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace strategy {

struct KalmanStrategyConfig {
    std::string instance_id = "kalman-indicator";
    ContractSpec contract = ContractSpec::stock("SPY");
    std::string bar_size = "1 day";
    std::string warmup_duration = "60 D";
    bool use_rth = true;

    bool include_intercept = true;
    KalmanConfig kalman{};

    std::size_t min_kalman_updates = 15;
    double entry_z = 0.35;      // Minimum |z_score| to open or reverse a position
    double exit_z = 0.10;       // Hysteresis floor: flatten when |z_score| drops below exit_z
    double full_size_z = 1.50;  // |z_score| at which target position reaches max_position_qty
    double max_position_qty = 100.0;
    double min_rebalance_qty = 10.0;
    bool allow_short = true;
    OrderType order_type = OrderType::Market;
    double limit_slippage_bps = 5.0;
    bool record_history = true;
};

struct KalmanStepSnapshot {
    std::string time{};
    double close = 0.0;
    double realized_return = 0.0;
    double predicted_return = 0.0;
    double predicted_std = 0.0;
    double z_score = 0.0;
    double measurement_noise = 0.0;
    double target_position = 0.0;
    bool is_warmup = false;
    std::vector<double> indicator_values{};
    std::vector<double> weights{};
    std::vector<double> weight_stds{};
};

class KalmanIndicatorStrategy final : public Strategy {
public:
    explicit KalmanIndicatorStrategy(
        KalmanStrategyConfig config,
        std::vector<std::unique_ptr<Indicator>> indicators = {});

    [[nodiscard]] static Result<KalmanStrategyConfig> parse_config(const nlohmann::json& j);
    [[nodiscard]] static Result<std::unique_ptr<Strategy>> from_json_config(const nlohmann::json& j);

    [[nodiscard]] std::string_view id() const noexcept override { return config_.instance_id; }
    [[nodiscard]] SubscriptionPlan subscriptions() const override;

    void on_warmup_bars(
        StrategyContext& ctx,
        const ContractSpec& contract,
        std::span<const BarData> bars) override;

    void on_bar(StrategyContext& ctx, const BarEvent& event) override;

    [[nodiscard]] const KalmanStrategyConfig& config() const noexcept { return config_; }
    [[nodiscard]] const KalmanRegressor& filter() const noexcept { return filter_; }
    [[nodiscard]] std::vector<std::string> feature_names() const;
    [[nodiscard]] const std::vector<KalmanStepSnapshot>& history() const noexcept { return history_; }
    void clear_history() noexcept { history_.clear(); }

private:
    double compute_target_position(double current_position, double z_score) const noexcept;
    void step_bar(StrategyContext& ctx, const BarData& bar, bool allow_trading);

    KalmanStrategyConfig config_;
    std::vector<std::unique_ptr<Indicator>> indicators_{};
    KalmanRegressor filter_;
    std::optional<double> prev_close_{};
    std::optional<std::vector<double>> prev_features_{};
    std::vector<KalmanStepSnapshot> history_{};
};

} // namespace strategy
