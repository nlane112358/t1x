#pragma once

#include "strategy/strategy.hpp"
#include "strategy/types.hpp"

#include <nlohmann/json.hpp>

#include <cstddef>
#include <deque>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace strategy {

struct SmaCrossoverConfig {
    std::string instance_id = "sma-crossover";
    ContractSpec contract = ContractSpec::stock("SPY");
    std::string bar_size = "5 mins";
    std::string warmup_duration = "2 D";
    bool use_rth = true;
    std::size_t fast_period = 10;
    std::size_t slow_period = 30;
    double order_quantity = 10.0;
    bool allow_short = false;
    double limit_slippage_bps = 5.0; // Limit buffer over bar close (0 = exact bar close)
    std::optional<double> take_profit_pct{}; // e.g. 0.02 = +2% bracket TP
    std::optional<double> stop_loss_pct{};   // e.g. 0.01 = -1% bracket SL
};

class SmaCrossoverStrategy final : public Strategy {
public:
    explicit SmaCrossoverStrategy(SmaCrossoverConfig config);

    [[nodiscard]] static Result<SmaCrossoverConfig> parse_config(const nlohmann::json& j);
    [[nodiscard]] static Result<std::unique_ptr<Strategy>> from_json_config(const nlohmann::json& j);

    [[nodiscard]] std::string_view id() const noexcept override { return config_.instance_id; }
    [[nodiscard]] SubscriptionPlan subscriptions() const override;

    void on_warmup_bars(
        StrategyContext& ctx,
        const ContractSpec& contract,
        std::span<const BarData> bars) override;

    void on_bar(StrategyContext& ctx, const BarEvent& event) override;

    [[nodiscard]] std::optional<double> fast_sma() const noexcept;
    [[nodiscard]] std::optional<double> slow_sma() const noexcept;
    [[nodiscard]] std::size_t sample_count() const noexcept { return closes_.size(); }

private:
    void push_close(double close);
    [[nodiscard]] static double compute_sma(const std::deque<double>& window, std::size_t period) noexcept;

    SmaCrossoverConfig config_;
    std::deque<double> closes_{};
    std::optional<int> prev_regime_{}; // +1 when fast > slow, -1 when fast < slow
};

} // namespace strategy
