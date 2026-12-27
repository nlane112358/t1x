#pragma once

#include "strategy/types.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace strategy::portfolio {

struct DrawdownConfig {
    bool enabled = true;
    double max_drawdown = 0.10;         // D_max in (0, 1); 0 disables drawdown scaling
    bool halt_at_max_drawdown = true;   // Latch halted state when effective DD >= D_max
    std::uint64_t cooldown_bars = 20;   // 0 = stay halted until reset_halt(); >0 = auto-recovery after cooldown
    double recovery_risk_scale = 0.50;  // Initial risk budget scale upon post-cooldown re-entry
    std::uint64_t recovery_ramp_bars = 20; // Bars to linearly ramp recovery scale back to 1.0

    [[nodiscard]] Result<void> validate() const {
        if (!std::isfinite(max_drawdown) || max_drawdown < 0.0 || max_drawdown >= 1.0) {
            return std::unexpected("DrawdownConfig::max_drawdown must be in [0, 1)");
        }
        if (!std::isfinite(recovery_risk_scale) ||
            recovery_risk_scale < 0.0 || recovery_risk_scale > 1.0) {
            return std::unexpected("DrawdownConfig::recovery_risk_scale must be in [0, 1]");
        }
        return {};
    }
};

struct DrawdownState {
    double equity = 0.0;
    double all_time_peak = 0.0;
    double risk_peak = 0.0;
    double drawdown = 0.0;            // True peak-to-trough drawdown: 1 - E / E_all_time_peak
    double effective_drawdown = 0.0;  // Drawdown from active risk anchor (resets on post-cooldown recovery)
    double risk_multiplier = 1.0;     // Continuous quadratic budget * recovery ramp (0 when halted)
    bool halted = false;
    std::uint64_t halted_bars = 0;
};

// Tracks high-water mark equity (adjusted for external cashflows), computes continuous
// quadratic drawdown risk scaling g(D) = max(0, 1 - D / D_max)^2, and manages an
// explicit halt + cooldown/recovery policy so a strategy cannot stay permanently dead.
class DrawdownTracker final {
public:
    explicit DrawdownTracker(DrawdownConfig config = {}) noexcept
        : cfg_(config) {}

    void reset() noexcept {
        initialized_ = false;
        all_time_peak_ = 0.0;
        risk_peak_ = 0.0;
        halted_ = false;
        halted_bars_ = 0;
        in_recovery_ = false;
        recovery_bars_ = 0;
        last_state_ = {};
    }

    // Shifts high-water marks for deposits (+) or withdrawals (-) so cashflows
    // are not misinterpreted as portfolio gains or drawdowns.
    void adjust_for_cashflow(double cashflow_delta) noexcept {
        if (!initialized_ || !std::isfinite(cashflow_delta)) return;
        all_time_peak_ = std::max(all_time_peak_ + cashflow_delta, 1e-12);
        risk_peak_ = std::max(risk_peak_ + cashflow_delta, 1e-12);
    }

    // Explicitly clears a halt and re-anchors the risk high-water mark to `equity`.
    void reset_halt(double equity) noexcept {
        if (!std::isfinite(equity) || equity <= 0.0) return;
        halted_ = false;
        halted_bars_ = 0;
        in_recovery_ = (cfg_.recovery_risk_scale < 1.0 && cfg_.recovery_ramp_bars > 0);
        recovery_bars_ = 0;
        risk_peak_ = equity;
        if (!initialized_) {
            all_time_peak_ = equity;
            initialized_ = true;
        }
    }

    [[nodiscard]] const DrawdownConfig& config() const noexcept { return cfg_; }
    [[nodiscard]] bool is_halted() const noexcept { return halted_; }
    [[nodiscard]] const DrawdownState& state() const noexcept { return last_state_; }

    [[nodiscard]] Result<DrawdownState> update(double equity) noexcept {
        if (!std::isfinite(equity) || equity <= 0.0) {
            return std::unexpected("DrawdownTracker equity must be finite and > 0");
        }

        if (!initialized_) {
            initialized_ = true;
            all_time_peak_ = equity;
            risk_peak_ = equity;
        }

        all_time_peak_ = std::max(all_time_peak_, equity);
        const double true_dd = std::clamp(1.0 - equity / all_time_peak_, 0.0, 1.0);

        if (!cfg_.enabled || cfg_.max_drawdown <= 0.0) {
            risk_peak_ = std::max(risk_peak_, equity);
            last_state_ = DrawdownState{
                .equity = equity,
                .all_time_peak = all_time_peak_,
                .risk_peak = risk_peak_,
                .drawdown = true_dd,
                .effective_drawdown = true_dd,
                .risk_multiplier = 1.0,
                .halted = false,
                .halted_bars = 0,
            };
            return last_state_;
        }

        if (halted_) {
            ++halted_bars_;
            if (cfg_.cooldown_bars > 0 && halted_bars_ >= cfg_.cooldown_bars) {
                // Re-enter with a fresh risk anchor and gradual risk ramp.
                halted_ = false;
                halted_bars_ = 0;
                risk_peak_ = equity;
                in_recovery_ = (cfg_.recovery_risk_scale < 1.0);
                recovery_bars_ = 0;
            } else {
                const double eff_dd = std::clamp(1.0 - equity / risk_peak_, 0.0, 1.0);
                last_state_ = DrawdownState{
                    .equity = equity,
                    .all_time_peak = all_time_peak_,
                    .risk_peak = risk_peak_,
                    .drawdown = true_dd,
                    .effective_drawdown = eff_dd,
                    .risk_multiplier = 0.0,
                    .halted = true,
                    .halted_bars = halted_bars_,
                };
                return last_state_;
            }
        }

        risk_peak_ = std::max(risk_peak_, equity);
        const double eff_dd = std::clamp(1.0 - equity / risk_peak_, 0.0, 1.0);

        if (eff_dd + 1e-12 >= cfg_.max_drawdown) {
            if (cfg_.halt_at_max_drawdown) {
                halted_ = true;
                halted_bars_ = 0;
                in_recovery_ = false;
                recovery_bars_ = 0;
            }
            last_state_ = DrawdownState{
                .equity = equity,
                .all_time_peak = all_time_peak_,
                .risk_peak = risk_peak_,
                .drawdown = true_dd,
                .effective_drawdown = eff_dd,
                .risk_multiplier = 0.0,
                .halted = halted_,
                .halted_bars = halted_bars_,
            };
            return last_state_;
        }

        const double remaining = std::clamp(1.0 - eff_dd / cfg_.max_drawdown, 0.0, 1.0);
        double multiplier = remaining * remaining;

        if (in_recovery_) {
            if (cfg_.recovery_ramp_bars == 0 || recovery_bars_ >= cfg_.recovery_ramp_bars) {
                in_recovery_ = false;
            } else {
                const double progress =
                    static_cast<double>(recovery_bars_) / static_cast<double>(cfg_.recovery_ramp_bars);
                const double ramp =
                    cfg_.recovery_risk_scale + (1.0 - cfg_.recovery_risk_scale) * progress;
                multiplier *= std::clamp(ramp, 0.0, 1.0);
                ++recovery_bars_;
            }
        }

        last_state_ = DrawdownState{
            .equity = equity,
            .all_time_peak = all_time_peak_,
            .risk_peak = risk_peak_,
            .drawdown = true_dd,
            .effective_drawdown = eff_dd,
            .risk_multiplier = multiplier,
            .halted = false,
            .halted_bars = 0,
        };
        return last_state_;
    }

private:
    DrawdownConfig cfg_{};
    bool initialized_ = false;
    double all_time_peak_ = 0.0;
    double risk_peak_ = 0.0;
    bool halted_ = false;
    std::uint64_t halted_bars_ = 0;
    bool in_recovery_ = false;
    std::uint64_t recovery_bars_ = 0;
    DrawdownState last_state_{};
};

} // namespace strategy::portfolio
