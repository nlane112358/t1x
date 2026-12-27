#include "strategy/kalman.hpp"

#include <algorithm>
#include <cmath>

namespace strategy {

KalmanRegressor::KalmanRegressor(
    std::size_t dimension,
    KalmanConfig config,
    bool has_intercept)
    : dim_(dimension),
      config_(config),
      has_intercept_(has_intercept) {
    reset();
}

void KalmanRegressor::reset() {
    weights_.assign(dim_, 0.0);
    cov_.assign(dim_ * dim_, 0.0);
    const double p0 = std::max(config_.initial_variance, 1e-12);
    for (std::size_t i = 0; i < dim_; ++i) {
        cov_[i * dim_ + i] = p0;
    }
    r_ = std::max(config_.measurement_noise, config_.min_measurement_noise);
    updates_ = 0;
}

std::vector<double> KalmanRegressor::weight_stds() const {
    std::vector<double> stds(dim_, 0.0);
    for (std::size_t i = 0; i < dim_; ++i) {
        stds[i] = std::sqrt(std::max(cov_[i * dim_ + i], 0.0));
    }
    return stds;
}

Result<KalmanPrediction> KalmanRegressor::predict(std::span<const double> features) const {
    if (features.size() != dim_) {
        return std::unexpected(
            "feature dimension mismatch: expected " + std::to_string(dim_) +
            ", got " + std::to_string(features.size()));
    }

    const double lambda = std::clamp(config_.weight_decay, 1e-6, 1.0);
    const double lambda_sq = lambda * lambda;
    const double q = std::max(config_.process_noise, 0.0);

    double mean = 0.0;
    for (std::size_t i = 0; i < dim_; ++i) {
        mean += features[i] * (lambda * weights_[i]);
    }

    // S = x^T (lambda^2 P + Q) x + R
    double quad = 0.0;
    for (std::size_t i = 0; i < dim_; ++i) {
        double p_pred_x_i = q * features[i];
        for (std::size_t j = 0; j < dim_; ++j) {
            p_pred_x_i += lambda_sq * cov_[i * dim_ + j] * features[j];
        }
        quad += features[i] * p_pred_x_i;
    }

    const double variance = std::max(quad + r_, std::max(config_.min_measurement_noise, 1e-14));
    const double std_dev = std::sqrt(variance);
    const double z_score = std_dev > 0.0 ? (mean / std_dev) : 0.0;

    return KalmanPrediction{
        .mean = mean,
        .variance = variance,
        .std_dev = std_dev,
        .z_score = z_score,
    };
}

Result<double> KalmanRegressor::update(std::span<const double> features, double target) {
    if (features.size() != dim_) {
        return std::unexpected(
            "feature dimension mismatch: expected " + std::to_string(dim_) +
            ", got " + std::to_string(features.size()));
    }
    if (!std::isfinite(target)) {
        return std::unexpected("KalmanRegressor target must be finite");
    }
    for (const double f : features) {
        if (!std::isfinite(f)) {
            return std::unexpected("KalmanRegressor features must be finite");
        }
    }

    // 1. State time-update: w_{t|t-1} = lambda * w_{t-1|t-1}, P_{t|t-1} = lambda^2 P + Q
    const double lambda = std::clamp(config_.weight_decay, 1e-6, 1.0);
    const double lambda_sq = lambda * lambda;
    const double q = std::max(config_.process_noise, 0.0);

    std::vector<double> w_pred(dim_, 0.0);
    std::vector<double> p_pred(dim_ * dim_, 0.0);
    for (std::size_t i = 0; i < dim_; ++i) {
        w_pred[i] = lambda * weights_[i];
        for (std::size_t j = 0; j < dim_; ++j) {
            p_pred[i * dim_ + j] = lambda_sq * cov_[i * dim_ + j];
        }
        p_pred[i * dim_ + i] += q;
    }

    // 2. Innovation: e = y - x^T w_{t|t-1}
    double y_hat = 0.0;
    for (std::size_t i = 0; i < dim_; ++i) {
        y_hat += features[i] * w_pred[i];
    }
    const double innovation = target - y_hat;

    // Adapt R_t before gain computation on the very first few samples if R_0 is wildly off-scale,
    // then update smoothly via outlier-clipped EWMA after each innovation.
    if (config_.adaptive_measurement_noise && updates_ == 0 && innovation * innovation > 0.0) {
        r_ = std::max(0.5 * r_ + 0.5 * (innovation * innovation), config_.min_measurement_noise);
    }

    // 3. P_{t|t-1} * x and innovation variance S = x^T P_{t|t-1} x + R_t
    std::vector<double> px(dim_, 0.0);
    double x_px = 0.0;
    for (std::size_t i = 0; i < dim_; ++i) {
        double sum = 0.0;
        for (std::size_t j = 0; j < dim_; ++j) {
            sum += p_pred[i * dim_ + j] * features[j];
        }
        px[i] = sum;
        x_px += features[i] * sum;
    }
    const double s = std::max(x_px + r_, std::max(config_.min_measurement_noise, 1e-14));

    // 4. Kalman gain K = (P_{t|t-1} x) / S and posterior state w_{t|t}
    std::vector<double> k(dim_, 0.0);
    for (std::size_t i = 0; i < dim_; ++i) {
        k[i] = px[i] / s;
        double updated_w = w_pred[i] + k[i] * innovation;
        const bool is_intercept_slot = has_intercept_ && (i == 0);
        if (config_.non_negative_weights && !is_intercept_slot && updated_w < 0.0) {
            updated_w = 0.0;
        }
        if (config_.max_abs_weight.has_value() && *config_.max_abs_weight > 0.0) {
            const double cap = *config_.max_abs_weight;
            updated_w = std::clamp(updated_w, -cap, cap);
        }
        weights_[i] = updated_w;
    }

    // 5. Joseph-form posterior covariance update:
    //    A = I - K x^T
    //    P_{t|t} = A * P_{t|t-1} * A^T + R_t * K * K^T
    std::vector<double> a(dim_ * dim_, 0.0);
    for (std::size_t i = 0; i < dim_; ++i) {
        for (std::size_t j = 0; j < dim_; ++j) {
            a[i * dim_ + j] = (i == j ? 1.0 : 0.0) - k[i] * features[j];
        }
    }

    std::vector<double> ap(dim_ * dim_, 0.0);
    for (std::size_t i = 0; i < dim_; ++i) {
        for (std::size_t j = 0; j < dim_; ++j) {
            double sum = 0.0;
            for (std::size_t m = 0; m < dim_; ++m) {
                sum += a[i * dim_ + m] * p_pred[m * dim_ + j];
            }
            ap[i * dim_ + j] = sum;
        }
    }

    std::vector<double> p_post(dim_ * dim_, 0.0);
    for (std::size_t i = 0; i < dim_; ++i) {
        for (std::size_t j = 0; j < dim_; ++j) {
            double sum = 0.0;
            for (std::size_t m = 0; m < dim_; ++m) {
                sum += ap[i * dim_ + m] * a[j * dim_ + m]; // A^T(m, j) == A(j, m)
            }
            p_post[i * dim_ + j] = sum + r_ * k[i] * k[j];
        }
    }

    // Enforce exact symmetry and positive diagonal floor.
    for (std::size_t i = 0; i < dim_; ++i) {
        p_post[i * dim_ + i] = std::max(p_post[i * dim_ + i], 1e-14);
        for (std::size_t j = i + 1; j < dim_; ++j) {
            const double sym = 0.5 * (p_post[i * dim_ + j] + p_post[j * dim_ + i]);
            p_post[i * dim_ + j] = sym;
            p_post[j * dim_ + i] = sym;
        }
    }
    cov_ = std::move(p_post);

    // 6. EWMA measurement variance update (clipped at 25x R_t to resist single-bar flash outliers)
    if (config_.adaptive_measurement_noise) {
        const double alpha = std::clamp(config_.measurement_ewma_alpha, 0.001, 0.5);
        const double fast_alpha = (updates_ < 10) ? std::max(alpha, 0.2) : alpha;
        const double clipped_sq_err = std::min(innovation * innovation, 25.0 * r_);
        r_ = std::max(
            (1.0 - fast_alpha) * r_ + fast_alpha * clipped_sq_err,
            config_.min_measurement_noise);
    }

    ++updates_;
    return innovation;
}

} // namespace strategy
