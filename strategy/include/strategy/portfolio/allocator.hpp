#pragma once

#include "strategy/types.hpp"

#include <algorithm>
#include <cmath>

namespace strategy::portfolio {

struct AllocationConfig {
    double target_volatility = 0.10;
    double volatility_floor = 0.05;
    double max_weight = 1.0;
    double max_drawdown = 0.10;
    double signal_scale = 2.0;
    bool allow_short = false;
    bool use_volatility_targeting = true;
    bool use_drawdown_scaling = true;

    [[nodiscard]] Result<void> validate() const {
        if (!std::isfinite(target_volatility) || target_volatility <= 0.0) {
            return std::unexpected("AllocationConfig::target_volatility must be finite and > 0");
        }
        if (!std::isfinite(volatility_floor) || volatility_floor <= 0.0) {
            return std::unexpected("AllocationConfig::volatility_floor must be finite and > 0");
        }
        if (!std::isfinite(max_weight) || max_weight <= 0.0) {
            return std::unexpected("AllocationConfig::max_weight must be finite and > 0");
        }
        if (!std::isfinite(max_drawdown) || max_drawdown < 0.0 || max_drawdown >= 1.0) {
            return std::unexpected("AllocationConfig::max_drawdown must be in [0, 1)");
        }
        if (!std::isfinite(signal_scale) || signal_scale <= 0.0) {
            return std::unexpected("AllocationConfig::signal_scale must be finite and > 0");
        }
        return {};
    }
};

struct MarketState {
    double velocity = 0.0;
    double velocity_variance = 1e-16;
    double annual_volatility = 0.10;
    double drawdown = 0.0;
    // Optional precomputed multiplier from DrawdownTracker (handles halt latch & recovery ramp).
    // Leave < 0 to compute directly from `drawdown` and `cfg.max_drawdown`.
    double drawdown_multiplier_override = -1.0;
};

struct AllocationDecision {
    double trend_score = 0.0;
    double signal = 0.0;
    double vol_scale = 1.0;
    double drawdown_multiplier = 1.0;
    double target_weight = 0.0;
};

// Risk-adaptive portfolio allocator combining:
//   signal a_t   = tanh(s_t / k), where s_t = mu_t / sqrt(P_{22,t})
//   vol scale    = sigma_target / max(sigma_annual, sigma_min)
//   dd mult g(D) = max(0, 1 - D / D_max)^2
//   weight w_t   = g(D_t) * clip(a_t * vol_scale, lower, max_weight)
class Allocator final {
public:
    explicit Allocator(AllocationConfig cfg = {}) noexcept
        : cfg_(cfg) {}

    [[nodiscard]] const AllocationConfig& config() const noexcept { return cfg_; }

    [[nodiscard]] AllocationDecision evaluate(const MarketState& s) const noexcept {
        if (!std::isfinite(s.velocity) || !std::isfinite(s.velocity_variance) ||
            !std::isfinite(s.annual_volatility) || !std::isfinite(s.drawdown)) {
            return {};
        }

        const double score =
            s.velocity / std::sqrt(std::max(s.velocity_variance, 1e-16));
        const double signal =
            std::tanh(score / std::max(cfg_.signal_scale, 1e-12));

        AllocationDecision out = evaluate_signal(
            signal,
            s.annual_volatility,
            s.drawdown,
            s.drawdown_multiplier_override);
        out.trend_score = score;
        return out;
    }

    // Allows non-Kalman signals (e.g., SMA crossover +1/0/-1) to share the identical
    // volatility-targeting and drawdown-protection engine for clean ablations.
    [[nodiscard]] AllocationDecision evaluate_signal(
        double signal,
        double annual_volatility,
        double drawdown,
        double drawdown_multiplier_override = -1.0) const noexcept {
        if (!std::isfinite(signal) || !std::isfinite(annual_volatility) || !std::isfinite(drawdown)) {
            return {};
        }

        const double bounded_signal = std::clamp(signal, -1.0, 1.0);
        const double vol_scale = cfg_.use_volatility_targeting
            ? (cfg_.target_volatility / std::max(annual_volatility, cfg_.volatility_floor))
            : 1.0;

        double dd_mult = 1.0;
        if (cfg_.use_drawdown_scaling) {
            if (std::isfinite(drawdown_multiplier_override) && drawdown_multiplier_override >= 0.0) {
                dd_mult = std::clamp(drawdown_multiplier_override, 0.0, 1.0);
            } else if (cfg_.max_drawdown > 0.0) {
                const double remaining =
                    std::clamp(1.0 - std::max(drawdown, 0.0) / cfg_.max_drawdown, 0.0, 1.0);
                dd_mult = remaining * remaining;
            }
        }

        const double lower = cfg_.allow_short ? -cfg_.max_weight : 0.0;
        const double target_w = dd_mult * std::clamp(bounded_signal * vol_scale, lower, cfg_.max_weight);

        return AllocationDecision{
            .trend_score = 0.0,
            .signal = bounded_signal,
            .vol_scale = vol_scale,
            .drawdown_multiplier = dd_mult,
            .target_weight = target_w,
        };
    }

    [[nodiscard]] double target_weight(const MarketState& s) const noexcept {
        return evaluate(s).target_weight;
    }

private:
    AllocationConfig cfg_{};
};

} // namespace strategy::portfolio
