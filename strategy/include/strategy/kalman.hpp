#pragma once

#include "strategy/types.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace strategy {

struct KalmanConfig {
    double initial_variance = 1e-4;
    double process_noise = 1e-7;          // Q = process_noise * I
    double measurement_noise = 1e-4;      // Initial R_0
    double min_measurement_noise = 1e-10; // Floor on R_t
    bool adaptive_measurement_noise = true;
    double measurement_ewma_alpha = 0.05; // EWMA learning rate for innovation variance R_t
    double weight_decay = 0.999;          // State transition shrinkage lambda in (0, 1]
    bool non_negative_weights = false;    // Optional w_i >= 0 constraint (intercept exempt)
    std::optional<double> max_abs_weight = 0.05;
    double max_measurement_noise = 1.0;   // Upper bound on R_t
};

struct KalmanPrediction {
    double mean = 0.0;
    double variance = 0.0;
    double std_dev = 0.0;
    double z_score = 0.0;
};

class KalmanRegressor {
public:
    KalmanRegressor(
        std::size_t dimension,
        KalmanConfig config = {},
        bool has_intercept = false);

    void reset();

    [[nodiscard]] std::size_t dimension() const noexcept { return dim_; }
    [[nodiscard]] std::uint64_t update_count() const noexcept { return updates_; }
    [[nodiscard]] double measurement_noise() const noexcept { return r_; }
    [[nodiscard]] const std::vector<double>& weights() const noexcept { return weights_; }
    [[nodiscard]] const std::vector<double>& covariance() const noexcept { return cov_; }
    [[nodiscard]] std::vector<double> weight_stds() const;

    // Computes 1-step-ahead predictive distribution y = x^T w_{t+1|t} + eps
    // without mutating state.
    [[nodiscard]] Result<KalmanPrediction> predict(std::span<const double> features) const;

    // Performs time-update (predict) + Joseph-form measurement update against realized target y.
    // Returns the pre-update innovation error (y - x^T w_{t|t-1}).
    Result<double> update(std::span<const double> features, double target);

private:
    std::size_t dim_ = 0;
    KalmanConfig config_{};
    bool has_intercept_ = false;
    std::vector<double> weights_{};
    std::vector<double> cov_{}; // Row-major dim_ x dim_
    // Pre-allocated scratch buffers so update() performs zero heap allocations.
    std::vector<double> w_pred_{};
    std::vector<double> p_pred_{};
    std::vector<double> px_{};
    std::vector<double> k_{};
    std::vector<double> a_{};
    std::vector<double> ap_{};
    std::vector<double> p_post_{};
    double r_ = 1e-4;
    std::uint64_t updates_ = 0;
};

} // namespace strategy
