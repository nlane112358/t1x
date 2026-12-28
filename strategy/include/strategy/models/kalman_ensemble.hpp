#pragma once

#include "strategy/models/kalman.hpp"
#include "strategy/types.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <optional>

namespace strategy::models {

struct KalmanHorizonConfig {
    AdaptiveKalmanConfig kalman{};
    double weight = 1.0;
};

struct EnsembleConfig {
    std::array<KalmanHorizonConfig, 3> horizons = {{
        {AdaptiveKalmanConfig{
             .trend_decay = 0.970,
             .adaptive_noise = true,
             .level_process_noise = 1.0,
             .velocity_process_noise = 2e-3,
             .measurement_noise_scale = 0.05,
             .shock_z_threshold = 4.0,
             .min_updates = 20,
         },
         0.20},
        {AdaptiveKalmanConfig{
             .trend_decay = 0.990,
             .adaptive_noise = true,
             .level_process_noise = 1.0,
             .velocity_process_noise = 2e-4,
             .measurement_noise_scale = 0.05,
             .shock_z_threshold = 4.0,
             .min_updates = 20,
         },
         0.35},
        {AdaptiveKalmanConfig{
             .trend_decay = 0.995,
             .adaptive_noise = true,
             .level_process_noise = 1.0,
             .velocity_process_noise = 2e-5,
             .measurement_noise_scale = 0.05,
             .shock_z_threshold = 4.0,
             .min_updates = 20,
         },
         0.45},
    }};

    [[nodiscard]] Result<void> validate() const {
        double w_sum = 0.0;
        for (const auto& h : horizons) {
            if (auto r = h.kalman.validate(); !r) return r;
            if (!std::isfinite(h.weight) || h.weight < 0.0) {
                return std::unexpected("EnsembleConfig horizon weights must be finite and >= 0");
            }
            w_sum += h.weight;
        }
        if (!std::isfinite(w_sum) || w_sum <= 0.0) {
            return std::unexpected("EnsembleConfig horizon weights must sum to > 0");
        }
        return {};
    }
};

struct EnsembleEstimate {
    KalmanEstimate fast{};
    KalmanEstimate medium{};
    KalmanEstimate slow{};
    double trend_score = 0.0;          // Weighted sum of standardized scores across horizons
    double horizon_agreement = 0.0;    // Fraction in [0, 1] agreeing on dominant sign
    double filtered_price = 0.0;       // From slow filter (anchor level)
    double velocity = 0.0;             // Weighted velocity across horizons
    double velocity_variance = 0.0;    // Conservative weighted variance across horizons
    double normalized_innovation = 0.0;// From slow filter
    double norm_innovation_ewma = 0.0; // Weighted EWMA of Z_t
    double nis_ewma_max = 1.0;         // Max EWMA of Z_t^2 across horizons
    bool shock_detected = false;       // Triggered by medium or slow horizon shock
    bool ready = false;
};

// Fixed-size, zero-allocation multi-speed Kalman ensemble (fast / medium / slow).
class MultiSpeedKalmanEnsemble final {
public:
    explicit MultiSpeedKalmanEnsemble(EnsembleConfig config = {}) noexcept
        : cfg_(config),
          filters_{{
              AdaptiveKalmanFilter(config.horizons[0].kalman),
              AdaptiveKalmanFilter(config.horizons[1].kalman),
              AdaptiveKalmanFilter(config.horizons[2].kalman),
          }} {}

    void reset() noexcept {
        for (auto& f : filters_) f.reset();
        last_estimate_ = {};
    }

    [[nodiscard]] const EnsembleConfig& config() const noexcept { return cfg_; }
    [[nodiscard]] bool ready() const noexcept {
        return filters_[0].ready() && filters_[1].ready() && filters_[2].ready();
    }
    [[nodiscard]] const EnsembleEstimate& last_estimate() const noexcept { return last_estimate_; }

    // Computes H-day persistence factor g(phi, H) = (1 - phi^H) / (1 - phi).
    [[nodiscard]] static double persistence_factor(double phi, double horizon_days) noexcept {
        if (horizon_days <= 0.0) return 0.0;
        if (phi >= 1.0 - 1e-12) return horizon_days;
        return (1.0 - std::pow(phi, horizon_days)) / (1.0 - phi);
    }

    // Weighted H-day raw log excess-return forecast and diagonal variance from Kalman state.
    [[nodiscard]] std::pair<double, double> forecast_horizon(double horizon_days) const noexcept {
        double w_sum = 0.0;
        double mu_h = 0.0;
        double var_h = 0.0;
        for (std::size_t i = 0; i < 3; ++i) {
            const double w = cfg_.horizons[i].weight;
            const double gf = persistence_factor(cfg_.horizons[i].kalman.trend_decay, horizon_days);
            const auto& est = filters_[i].last_estimate();
            mu_h += w * (est.velocity * gf);
            var_h += w * (gf * gf * est.velocity_variance);
            w_sum += w;
        }
        if (w_sum <= 0.0) return {0.0, 0.0};
        return {mu_h / w_sum, var_h / w_sum};
    }

    [[nodiscard]] Result<EnsembleEstimate> update(
        double log_price,
        std::optional<double> prior_return_variance = std::nullopt,
        std::optional<double> bid_ask_spread_rel = std::nullopt) noexcept {
        std::array<KalmanEstimate, 3> ests{};
        for (std::size_t i = 0; i < 3; ++i) {
            auto r = filters_[i].update(log_price, prior_return_variance, bid_ask_spread_rel);
            if (!r) return std::unexpected(r.error());
            ests[i] = *r;
        }

        double w_sum = 0.0;
        double score = 0.0;
        double vel = 0.0;
        double vel_var = 0.0;
        double norm_z_ewma = 0.0;
        double nis_max = 0.0;
        double pos_w = 0.0;
        double neg_w = 0.0;
        for (std::size_t i = 0; i < 3; ++i) {
            const double w = cfg_.horizons[i].weight;
            w_sum += w;
            score += w * ests[i].trend_score;
            vel += w * ests[i].velocity;
            vel_var += w * ests[i].velocity_variance;
            norm_z_ewma += w * ests[i].norm_innovation_ewma;
            nis_max = std::max(nis_max, ests[i].nis_ewma);
            if (ests[i].trend_score > 0.0) {
                pos_w += w;
            } else if (ests[i].trend_score < 0.0) {
                neg_w += w;
            }
        }
        const double inv_w = w_sum > 0.0 ? (1.0 / w_sum) : 0.0;
        score *= inv_w;
        vel *= inv_w;
        vel_var *= inv_w;
        norm_z_ewma *= inv_w;
        const double agreement = std::max(pos_w, neg_w) * inv_w;

        last_estimate_ = EnsembleEstimate{
            .fast = ests[0],
            .medium = ests[1],
            .slow = ests[2],
            .trend_score = score,
            .horizon_agreement = agreement,
            .filtered_price = ests[2].filtered_price,
            .velocity = vel,
            .velocity_variance = vel_var,
            .normalized_innovation = ests[2].normalized_innovation,
            .norm_innovation_ewma = norm_z_ewma,
            .nis_ewma_max = nis_max,
            .shock_detected = ests[1].shock_detected || ests[2].shock_detected,
            .ready = ready(),
        };
        return last_estimate_;
    }

private:
    EnsembleConfig cfg_{};
    std::array<AdaptiveKalmanFilter, 3> filters_;
    EnsembleEstimate last_estimate_{};
};

} // namespace strategy::models
