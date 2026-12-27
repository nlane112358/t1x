#pragma once

#include "strategy/types.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>

namespace strategy::models {

// Configuration for the two-state damped volatility-adaptive Kalman filter.
// State vector:
//   x_t = [log(P_t), mu_t]^T
// Transition:
//   F = [[1, 1], [0, phi]],  0 < phi <= 1
// Observation:
//   H = [1, 0],  z_t = log(P_t)
struct AdaptiveKalmanConfig {
    double trend_decay = 0.995;              // phi in (0, 1]; controls trend persistence
    bool adaptive_noise = true;              // Scale Q_t and R_t by pre-prediction return variance
    double level_process_noise = 1.0;        // q_p (multiplier of sigma_t^2 when adaptive, else raw Q_00)
    double velocity_process_noise = 2e-5;    // q_v (multiplier of sigma_t^2 when adaptive, else raw Q_11)
    double measurement_noise_scale = 0.05;   // r_scale (multiplier of sigma_t^2 when adaptive)
    double measurement_noise = 1e-5;         // Fixed R when adaptive_noise == false (and fallback var)
    double min_measurement_noise = 1e-10;    // Lower bound on R_t
    double max_measurement_noise = 1.0;      // Upper bound on R_t
    double min_return_variance = 1e-10;      // Lower bound on causal sigma_t^2
    double max_return_variance = 1.0;        // Upper bound on causal sigma_t^2
    double initial_level_variance = 1e-4;    // Initial P_00 when no prior variance is supplied
    double initial_velocity_variance = 1e-6; // Initial P_11 when no prior variance is supplied
    double shock_z_threshold = 4.0;          // |Z_t| >= threshold flags a market shock / bad tick
    double calibration_ewma_alpha = 0.05;    // EWMA rate for innovation mean & NIS diagnostics
    std::uint64_t min_updates = 20;          // Updates required before estimate.ready == true

    [[nodiscard]] Result<void> validate() const {
        if (!std::isfinite(trend_decay) || trend_decay <= 0.0 || trend_decay > 1.0) {
            return std::unexpected("AdaptiveKalmanConfig::trend_decay must be in (0, 1]");
        }
        if (!std::isfinite(level_process_noise) || level_process_noise < 0.0 ||
            !std::isfinite(velocity_process_noise) || velocity_process_noise < 0.0) {
            return std::unexpected("AdaptiveKalmanConfig process noises must be finite and >= 0");
        }
        if (!std::isfinite(measurement_noise_scale) || measurement_noise_scale < 0.0) {
            return std::unexpected("AdaptiveKalmanConfig::measurement_noise_scale must be finite and >= 0");
        }
        if (!std::isfinite(measurement_noise) || measurement_noise <= 0.0 ||
            !std::isfinite(min_measurement_noise) || min_measurement_noise <= 0.0 ||
            !std::isfinite(max_measurement_noise) || max_measurement_noise < min_measurement_noise) {
            return std::unexpected("AdaptiveKalmanConfig measurement noise bounds are invalid");
        }
        if (!std::isfinite(min_return_variance) || min_return_variance <= 0.0 ||
            !std::isfinite(max_return_variance) || max_return_variance < min_return_variance) {
            return std::unexpected("AdaptiveKalmanConfig return variance bounds are invalid");
        }
        if (!std::isfinite(initial_level_variance) || initial_level_variance <= 0.0 ||
            !std::isfinite(initial_velocity_variance) || initial_velocity_variance <= 0.0) {
            return std::unexpected("AdaptiveKalmanConfig initial variances must be finite and > 0");
        }
        if (!std::isfinite(shock_z_threshold) || shock_z_threshold <= 0.0) {
            return std::unexpected("AdaptiveKalmanConfig::shock_z_threshold must be finite and > 0");
        }
        if (!std::isfinite(calibration_ewma_alpha) ||
            calibration_ewma_alpha <= 0.0 || calibration_ewma_alpha > 1.0) {
            return std::unexpected("AdaptiveKalmanConfig::calibration_ewma_alpha must be in (0, 1]");
        }
        return {};
    }
};

struct KalmanEstimate {
    double filtered_log_price = 0.0;
    double filtered_price = 0.0;
    double velocity = 0.0;
    double level_variance = 0.0;
    double level_velocity_covariance = 0.0;
    double velocity_variance = 0.0;
    double velocity_std = 0.0;
    double trend_score = 0.0;            // velocity / sqrt(max(velocity_variance, 1e-16))
    double innovation = 0.0;             // nu_t = z_t - H * x_{t|t-1}
    double innovation_variance = 0.0;    // S_t = H * P_{t|t-1} * H^T + R_t
    double normalized_innovation = 0.0;  // Z_t = nu_t / sqrt(S_t)
    double process_noise_level = 0.0;    // Q_00 used for this step
    double process_noise_velocity = 0.0; // Q_11 used for this step
    double measurement_noise = 0.0;      // R_t used for this step
    double norm_innovation_ewma = 0.0;   // Running EWMA of Z_t (target ~ 0)
    double nis_ewma = 1.0;               // Running EWMA of Z_t^2 (target ~ 1)
    bool shock_detected = false;
    bool ready = false;
};

// Fixed-size, zero-allocation, Joseph-form two-state damped adaptive Kalman filter.
// Pure scalar arithmetic with constant-time updates and deterministic replay.
class AdaptiveKalmanFilter final {
public:
    explicit AdaptiveKalmanFilter(AdaptiveKalmanConfig config = {}) noexcept
        : cfg_(config) {}

    void reset() noexcept {
        initialized_ = false;
        updates_ = 0;
        level_ = 0.0;
        velocity_ = 0.0;
        p00_ = 0.0;
        p01_ = 0.0;
        p11_ = 0.0;
        last_observation_ = 0.0;
        internal_return_var_ = 0.0;
        internal_return_count_ = 0;
        norm_innov_ewma_ = 0.0;
        nis_ewma_ = 1.0;
        last_estimate_ = {};
    }

    [[nodiscard]] const AdaptiveKalmanConfig& config() const noexcept { return cfg_; }
    [[nodiscard]] bool initialized() const noexcept { return initialized_; }
    [[nodiscard]] bool ready() const noexcept { return updates_ >= cfg_.min_updates; }
    [[nodiscard]] std::uint64_t update_count() const noexcept { return updates_; }
    [[nodiscard]] const KalmanEstimate& last_estimate() const noexcept { return last_estimate_; }

    // Updates the filter with a log-price observation z_t = log(P_t).
    // If `prior_return_variance` is supplied, it must be computed strictly from returns
    // available BEFORE bar t so noise adaptation remains causal. If omitted while
    // `adaptive_noise == true`, an internal causal EWMA of prior log-price changes is used.
    // `bid_ask_spread_rel` is optional (ask - bid) / mid to add microstructure noise to R_t.
    [[nodiscard]] Result<KalmanEstimate> update(
        double log_price,
        std::optional<double> prior_return_variance = std::nullopt,
        std::optional<double> bid_ask_spread_rel = std::nullopt) noexcept {
        if (!std::isfinite(log_price)) {
            return std::unexpected("AdaptiveKalmanFilter log_price must be finite");
        }
        if (prior_return_variance.has_value() &&
            (!std::isfinite(*prior_return_variance) || *prior_return_variance < 0.0)) {
            return std::unexpected("AdaptiveKalmanFilter prior_return_variance must be finite and >= 0");
        }
        if (bid_ask_spread_rel.has_value() &&
            (!std::isfinite(*bid_ask_spread_rel) || *bid_ask_spread_rel < 0.0)) {
            return std::unexpected("AdaptiveKalmanFilter bid_ask_spread_rel must be finite and >= 0");
        }

        const double phi = std::clamp(cfg_.trend_decay, 1e-6, 1.0);
        const double min_r = std::max(cfg_.min_measurement_noise, 1e-16);
        const double max_r = std::max(cfg_.max_measurement_noise, min_r);
        const double min_v = std::max(cfg_.min_return_variance, 1e-16);
        const double max_v = std::max(cfg_.max_return_variance, min_v);

        double eff_var = 0.0;
        if (prior_return_variance.has_value()) {
            eff_var = std::clamp(*prior_return_variance, min_v, max_v);
        } else if (internal_return_count_ > 0) {
            eff_var = std::clamp(internal_return_var_, min_v, max_v);
        } else {
            eff_var = std::clamp(cfg_.measurement_noise, min_v, max_v);
        }

        double spread_var = 0.0;
        if (bid_ask_spread_rel.has_value() && *bid_ask_spread_rel > 0.0) {
            const double half_spread = 0.5 * *bid_ask_spread_rel;
            spread_var = half_spread * half_spread;
        }

        const double q00 = cfg_.adaptive_noise
            ? (eff_var * std::max(cfg_.level_process_noise, 0.0))
            : std::max(cfg_.level_process_noise, 0.0);
        const double q11 = cfg_.adaptive_noise
            ? (eff_var * std::max(cfg_.velocity_process_noise, 0.0))
            : std::max(cfg_.velocity_process_noise, 0.0);
        const double base_r = cfg_.adaptive_noise
            ? (eff_var * std::max(cfg_.measurement_noise_scale, 0.0))
            : std::max(cfg_.measurement_noise, min_r);
        const double r_t = std::clamp(base_r + spread_var, min_r, max_r);

        if (!initialized_) {
            level_ = log_price;
            velocity_ = 0.0;
            p00_ = cfg_.adaptive_noise
                ? std::clamp(r_t, min_r, max_r)
                : std::max(cfg_.initial_level_variance, 1e-16);
            p01_ = 0.0;
            p11_ = cfg_.adaptive_noise
                ? std::max(eff_var * std::max(cfg_.velocity_process_noise, 1e-5), 1e-16)
                : std::max(cfg_.initial_velocity_variance, 1e-16);
            last_observation_ = log_price;
            initialized_ = true;
            updates_ = 1;

            const double vel_std = std::sqrt(std::max(p11_, 1e-16));
            last_estimate_ = KalmanEstimate{
                .filtered_log_price = level_,
                .filtered_price = std::exp(level_),
                .velocity = velocity_,
                .level_variance = p00_,
                .level_velocity_covariance = p01_,
                .velocity_variance = p11_,
                .velocity_std = vel_std,
                .trend_score = 0.0,
                .innovation = 0.0,
                .innovation_variance = r_t,
                .normalized_innovation = 0.0,
                .process_noise_level = q00,
                .process_noise_velocity = q11,
                .measurement_noise = r_t,
                .norm_innovation_ewma = norm_innov_ewma_,
                .nis_ewma = nis_ewma_,
                .shock_detected = false,
                .ready = ready(),
            };
            return last_estimate_;
        }

        // 1. Time update (prediction): x_{t|t-1} = F x_{t-1|t-1}, P_{t|t-1} = F P F^T + Q_t
        const double l_pred = level_ + velocity_;
        const double v_pred = phi * velocity_;

        const double a00 = p00_ + 2.0 * p01_ + p11_ + q00;
        const double a01 = phi * (p01_ + p11_);
        const double a11 = phi * phi * p11_ + q11;

        // 2. Innovation diagnostics
        const double innovation = log_price - l_pred;
        const double s_t = std::max(a00 + r_t, 1e-16);
        const double norm_innov = innovation / std::sqrt(s_t);
        const bool shock = std::abs(norm_innov) >= cfg_.shock_z_threshold;

        // 3. Kalman gain K = P_{t|t-1} H^T / S_t
        const double k0 = a00 / s_t;
        const double k1 = a01 / s_t;

        // 4. Posterior state update
        level_ = l_pred + k0 * innovation;
        velocity_ = v_pred + k1 * innovation;

        // 5. Joseph-form posterior covariance update:
        //    M = I - K H = [[1 - k0, 0], [-k1, 1]]
        //    P_{t|t} = M * P_{t|t-1} * M^T + R_t * K * K^T
        const double m0 = 1.0 - k0;
        const double p00_post = m0 * m0 * a00 + r_t * k0 * k0;
        const double p01_post = m0 * (a01 - k1 * a00) + r_t * k0 * k1;
        const double p11_post = k1 * k1 * a00 - 2.0 * k1 * a01 + a11 + r_t * k1 * k1;

        p00_ = std::max(p00_post, 1e-16);
        p11_ = std::max(p11_post, 1e-16);
        const double cs_limit = std::sqrt(p00_ * p11_);
        p01_ = std::clamp(p01_post, -cs_limit, cs_limit);

        // 6. Update causal internal return variance AFTER prediction/update for step t+1
        const double obs_ret = log_price - last_observation_;
        last_observation_ = log_price;
        ++internal_return_count_;
        const double n_r = static_cast<double>(internal_return_count_);
        const double vol_decay = std::min(0.94, (n_r - 1.0) / n_r);
        internal_return_var_ = std::clamp(
            vol_decay * internal_return_var_ + (1.0 - vol_decay) * (obs_ret * obs_ret),
            min_v,
            max_v);

        // 7. Update online calibration diagnostics (EWMA of Z_t and NIS = Z_t^2)
        const double alpha = std::clamp(cfg_.calibration_ewma_alpha, 1e-4, 1.0);
        const double eff_alpha = (updates_ == 1) ? 1.0 : std::max(alpha, 1.0 / static_cast<double>(updates_));
        norm_innov_ewma_ = (1.0 - eff_alpha) * norm_innov_ewma_ + eff_alpha * norm_innov;
        nis_ewma_ = (1.0 - eff_alpha) * nis_ewma_ + eff_alpha * (norm_innov * norm_innov);

        ++updates_;

        const double vel_std = std::sqrt(p11_);
        const double trend_score = velocity_ / vel_std;

        last_estimate_ = KalmanEstimate{
            .filtered_log_price = level_,
            .filtered_price = std::exp(level_),
            .velocity = velocity_,
            .level_variance = p00_,
            .level_velocity_covariance = p01_,
            .velocity_variance = p11_,
            .velocity_std = vel_std,
            .trend_score = trend_score,
            .innovation = innovation,
            .innovation_variance = s_t,
            .normalized_innovation = norm_innov,
            .process_noise_level = q00,
            .process_noise_velocity = q11,
            .measurement_noise = r_t,
            .norm_innovation_ewma = norm_innov_ewma_,
            .nis_ewma = nis_ewma_,
            .shock_detected = shock,
            .ready = ready(),
        };
        return last_estimate_;
    }

private:
    AdaptiveKalmanConfig cfg_{};
    bool initialized_ = false;
    std::uint64_t updates_ = 0;

    double level_ = 0.0;
    double velocity_ = 0.0;
    double p00_ = 0.0;
    double p01_ = 0.0;
    double p11_ = 0.0;

    double last_observation_ = 0.0;
    double internal_return_var_ = 0.0;
    std::uint64_t internal_return_count_ = 0;

    double norm_innov_ewma_ = 0.0;
    double nis_ewma_ = 1.0;

    KalmanEstimate last_estimate_{};
};

} // namespace strategy::models
