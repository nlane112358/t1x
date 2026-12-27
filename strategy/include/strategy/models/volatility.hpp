#pragma once

#include "strategy/types.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>

namespace strategy::models {

struct VolatilityConfig {
    double decay = 0.94;          // EWMA lambda in [0, 1) (0.94 = RiskMetrics daily decay)
    double bars_per_year = 252.0; // 252 for 1d, 1638 for 1h RTH, 19656 for 5m RTH
    std::uint64_t min_samples = 15;
    double min_variance = 1e-10;
    double max_variance = 1.0;

    [[nodiscard]] Result<void> validate() const {
        if (!std::isfinite(decay) || decay < 0.0 || decay >= 1.0) {
            return std::unexpected("VolatilityConfig::decay must be in [0, 1)");
        }
        if (!std::isfinite(bars_per_year) || bars_per_year <= 0.0) {
            return std::unexpected("VolatilityConfig::bars_per_year must be finite and > 0");
        }
        if (!std::isfinite(min_variance) || min_variance <= 0.0 ||
            !std::isfinite(max_variance) || max_variance < min_variance) {
            return std::unexpected("VolatilityConfig variance bounds are invalid");
        }
        return {};
    }
};

// Exponentially weighted zero-mean log-return volatility estimator:
//   sigma_t^2 = lambda * sigma_{t-1}^2 + (1 - lambda) * r_t^2
// Uses an exact running mean of r_i^2 until (n - 1) / n reaches lambda to eliminate
// early-sample sensitivity to the first return.
class EwmaVolatility final {
public:
    explicit EwmaVolatility(VolatilityConfig config = {}) noexcept
        : cfg_(config) {}

    void reset() noexcept {
        prev_price_.reset();
        variance_ = 0.0;
        last_return_ = 0.0;
        return_count_ = 0;
    }

    [[nodiscard]] const VolatilityConfig& config() const noexcept { return cfg_; }
    [[nodiscard]] bool has_variance() const noexcept { return return_count_ > 0; }
    [[nodiscard]] bool ready() const noexcept { return return_count_ >= cfg_.min_samples; }
    [[nodiscard]] std::uint64_t return_count() const noexcept { return return_count_; }
    [[nodiscard]] double last_return() const noexcept { return last_return_; }
    [[nodiscard]] double bar_variance() const noexcept { return variance_; }
    [[nodiscard]] double bar_volatility() const noexcept { return std::sqrt(std::max(variance_, 0.0)); }
    [[nodiscard]] double annualized() const noexcept {
        return std::sqrt(std::max(variance_, 0.0) * std::max(cfg_.bars_per_year, 1.0));
    }

    // Updates EWMA variance with a positive, finite bar close price.
    // Returns the updated bar variance (or nullopt on the very first price).
    [[nodiscard]] Result<std::optional<double>> update(double price) noexcept {
        if (!std::isfinite(price) || price <= 0.0) {
            return std::unexpected("EwmaVolatility price must be finite and > 0");
        }

        if (!prev_price_.has_value()) {
            prev_price_ = price;
            return std::optional<double>{std::nullopt};
        }

        const double ret = std::log(price / *prev_price_);
        prev_price_ = price;
        last_return_ = ret;
        ++return_count_;

        const double n = static_cast<double>(return_count_);
        const double eff_decay = std::min(cfg_.decay, (n - 1.0) / n);
        const double min_v = std::max(cfg_.min_variance, 1e-16);
        const double max_v = std::max(cfg_.max_variance, min_v);
        variance_ = std::clamp(
            eff_decay * variance_ + (1.0 - eff_decay) * (ret * ret),
            min_v,
            max_v);

        return std::optional<double>{variance_};
    }

private:
    VolatilityConfig cfg_{};
    std::optional<double> prev_price_{};
    double variance_ = 0.0;
    double last_return_ = 0.0;
    std::uint64_t return_count_ = 0;
};

} // namespace strategy::models
