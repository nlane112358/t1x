#pragma once

#include "strategy/types.hpp"

#include <algorithm>
#include <cmath>

namespace strategy::execution {

struct RebalanceConfig {
    double rebalance_band = 0.025;          // No-trade region |w_target - w_current| < epsilon
    double adjustment_rate = 1.0;           // Partial adjustment factor in (0, 1]
    double min_trade_shares = 1.0;          // Suppress tiny share orders (except full exits)
    double emergency_reduction_ratio = 0.25;// Bypass band/schedule when gross exposure drops >= ratio
    bool shock_suspend_increases = true;    // Block exposure increases when Kalman shock triggers

    [[nodiscard]] Result<void> validate() const {
        if (!std::isfinite(rebalance_band) || rebalance_band < 0.0) {
            return std::unexpected("RebalanceConfig::rebalance_band must be finite and >= 0");
        }
        if (!std::isfinite(adjustment_rate) || adjustment_rate <= 0.0 || adjustment_rate > 1.0) {
            return std::unexpected("RebalanceConfig::adjustment_rate must be in (0, 1]");
        }
        if (!std::isfinite(min_trade_shares) || min_trade_shares < 0.0) {
            return std::unexpected("RebalanceConfig::min_trade_shares must be finite and >= 0");
        }
        if (!std::isfinite(emergency_reduction_ratio) ||
            emergency_reduction_ratio <= 0.0 || emergency_reduction_ratio > 1.0) {
            return std::unexpected("RebalanceConfig::emergency_reduction_ratio must be in (0, 1]");
        }
        return {};
    }
};

struct RebalanceDecision {
    double current_weight = 0.0;
    double raw_target_weight = 0.0;
    double desired_weight = 0.0;
    double current_shares = 0.0;
    double target_shares = 0.0;
    double delta_shares = 0.0;
    bool should_trade = false;
    bool is_emergency_reduction = false;
    bool blocked_by_shock = false;
    bool blocked_by_band = false;
    bool blocked_by_schedule = false;
};

// Pure cost-aware portfolio rebalancing planner independent of broker/framework state.
// Emergency risk reductions bypass ordinary turnover restrictions, no-trade bands,
// and periodic rebalance schedules.
class Rebalancer final {
public:
    explicit Rebalancer(RebalanceConfig config = {}) noexcept
        : cfg_(config) {}

    [[nodiscard]] const RebalanceConfig& config() const noexcept { return cfg_; }

    [[nodiscard]] RebalanceDecision plan(
        double equity,
        double price,
        double current_shares,
        double target_weight,
        bool shock_detected = false,
        bool schedule_allows_trade = true,
        bool force_emergency = false) const noexcept {
        RebalanceDecision d{};
        if (!std::isfinite(equity) || equity <= 0.0 ||
            !std::isfinite(price) || price <= 0.0 ||
            !std::isfinite(current_shares) || !std::isfinite(target_weight)) {
            return d;
        }

        const double current_weight = (current_shares * price) / equity;
        d.current_weight = current_weight;
        d.raw_target_weight = target_weight;
        d.desired_weight = current_weight;
        d.current_shares = current_shares;
        d.target_shares = current_shares;

        const double abs_cur = std::abs(current_weight);
        const double abs_tgt = std::abs(target_weight);
        const bool same_sign = (current_weight * target_weight) >= 0.0;
        const bool is_exit_to_flat = (abs_tgt <= 1e-12 && abs_cur > 1e-12);
        const bool is_large_derisk =
            same_sign && abs_cur > 1e-12 &&
            ((abs_cur - abs_tgt) >= cfg_.emergency_reduction_ratio * abs_cur);

        d.is_emergency_reduction = force_emergency || is_exit_to_flat || is_large_derisk;

        double effective_target = target_weight;
        if (!d.is_emergency_reduction && shock_detected && cfg_.shock_suspend_increases) {
            if (!same_sign) {
                // During a shock, flatten rather than flipping into fresh opposing risk.
                effective_target = 0.0;
                d.is_emergency_reduction = true;
                d.blocked_by_shock = true;
            } else if (abs_tgt > abs_cur) {
                d.blocked_by_shock = true;
                return d;
            }
        }

        if (!d.is_emergency_reduction) {
            if (!schedule_allows_trade) {
                d.blocked_by_schedule = true;
                return d;
            }
            if (std::abs(effective_target - current_weight) < cfg_.rebalance_band) {
                d.blocked_by_band = true;
                return d;
            }
            effective_target =
                current_weight + cfg_.adjustment_rate * (effective_target - current_weight);
        }

        const double raw_shares = (equity * effective_target) / price;
        const double target_shares = std::trunc(raw_shares + (raw_shares >= 0.0 ? 1e-9 : -1e-9));
        const double delta_shares = target_shares - current_shares;
        const bool is_full_flatten = (std::abs(target_shares) <= 1e-12 && std::abs(current_shares) > 1e-12);

        d.desired_weight = effective_target;
        d.target_shares = target_shares;
        d.delta_shares = delta_shares;
        d.should_trade = is_full_flatten || (std::abs(delta_shares) >= std::max(cfg_.min_trade_shares, 1.0));
        return d;
    }

private:
    RebalanceConfig cfg_{};
};

} // namespace strategy::execution
