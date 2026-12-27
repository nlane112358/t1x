#pragma once

#include "strategy/types.hpp"

#include <nlohmann/json.hpp>

#include <cstddef>
#include <deque>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace strategy {

// Polymorphic interface for streaming bar indicators.
// Built-in implementations emit dimensionless, volatility-normalized signals
// roughly centered around 0 with unit scale (clamped to [-clip, +clip]) so
// Kalman filter state weights are directly comparable across factors.
class Indicator {
public:
    Indicator() = default;
    virtual ~Indicator() = default;

    Indicator(const Indicator&) = delete;
    Indicator& operator=(const Indicator&) = delete;

    [[nodiscard]] virtual std::string_view name() const noexcept = 0;
    virtual void reset() = 0;
    [[nodiscard]] virtual std::optional<double> update(const BarData& bar) = 0;
    [[nodiscard]] virtual std::optional<double> value() const noexcept = 0;
};

// Trend factor: (EMA_fast - EMA_slow) normalized by slow-scaled EWMA price change std.
class EmaSpreadIndicator final : public Indicator {
public:
    EmaSpreadIndicator(
        std::size_t fast_period = 8,
        std::size_t slow_period = 21,
        double clip = 3.0,
        std::string custom_name = "");

    [[nodiscard]] std::string_view name() const noexcept override { return name_; }
    void reset() override;
    [[nodiscard]] std::optional<double> update(const BarData& bar) override;
    [[nodiscard]] std::optional<double> value() const noexcept override { return current_; }

private:
    std::size_t fast_period_;
    std::size_t slow_period_;
    double clip_;
    std::string name_;
    std::size_t count_ = 0;
    double fast_ema_ = 0.0;
    double slow_ema_ = 0.0;
    double prev_close_ = 0.0;
    double ewma_diff_var_ = 0.0;
    std::optional<double> current_{};
};

// Momentum factor: N-bar log return standardized by sqrt(N) * EWMA 1-bar return std.
class RocIndicator final : public Indicator {
public:
    RocIndicator(
        std::size_t period = 10,
        double clip = 3.0,
        std::string custom_name = "");

    [[nodiscard]] std::string_view name() const noexcept override { return name_; }
    void reset() override;
    [[nodiscard]] std::optional<double> update(const BarData& bar) override;
    [[nodiscard]] std::optional<double> value() const noexcept override { return current_; }

private:
    std::size_t period_;
    double clip_;
    std::string name_;
    std::deque<double> closes_{};
    double ewma_ret_var_ = 0.0;
    std::optional<double> current_{};
};

// Oscillator factor: Wilder's RSI centered around 0 via (RSI - 50) / 25 in [-2, +2].
class RsiIndicator final : public Indicator {
public:
    RsiIndicator(
        std::size_t period = 14,
        std::string custom_name = "");

    [[nodiscard]] std::string_view name() const noexcept override { return name_; }
    void reset() override;
    [[nodiscard]] std::optional<double> update(const BarData& bar) override;
    [[nodiscard]] std::optional<double> value() const noexcept override { return current_; }

private:
    std::size_t period_;
    std::string name_;
    std::size_t diff_count_ = 0;
    double prev_close_ = 0.0;
    double avg_gain_ = 0.0;
    double avg_loss_ = 0.0;
    std::optional<double> current_{};
};

// Mean-reversion factor: -(close - SMA_N) / std_N, positive when oversold below band.
class BollingerZScoreIndicator final : public Indicator {
public:
    BollingerZScoreIndicator(
        std::size_t period = 20,
        double clip = 3.0,
        std::string custom_name = "");

    [[nodiscard]] std::string_view name() const noexcept override { return name_; }
    void reset() override;
    [[nodiscard]] std::optional<double> update(const BarData& bar) override;
    [[nodiscard]] std::optional<double> value() const noexcept override { return current_; }

private:
    std::size_t period_;
    double clip_;
    std::string name_;
    std::deque<double> closes_{};
    std::optional<double> current_{};
};

// Mean-reversion value anchor: -(close - rolling_VWAP) / rolling_price_std.
// Uses bar.wap when > 0, otherwise typical price (high + low + close) / 3.
class VwapDeviationIndicator final : public Indicator {
public:
    VwapDeviationIndicator(
        std::size_t period = 20,
        double clip = 3.0,
        std::string custom_name = "");

    [[nodiscard]] std::string_view name() const noexcept override { return name_; }
    void reset() override;
    [[nodiscard]] std::optional<double> update(const BarData& bar) override;
    [[nodiscard]] std::optional<double> value() const noexcept override { return current_; }

private:
    struct Sample {
        double close = 0.0;
        double wap = 0.0;
        double volume = 0.0;
    };

    std::size_t period_;
    double clip_;
    std::string name_;
    std::deque<Sample> window_{};
    std::optional<double> current_{};
};

[[nodiscard]] Result<std::unique_ptr<Indicator>> create_indicator(const nlohmann::json& spec);
[[nodiscard]] std::vector<std::unique_ptr<Indicator>> create_default_indicators();

} // namespace strategy
