#pragma once

#include "strategy/models/bayesian_momentum.hpp"
#include "strategy/types.hpp"

#include <algorithm>
#include <cmath>
#include <span>
#include <vector>

namespace strategy::portfolio {

// Optimizer-free, long-only, unlevered conviction-budgeted portfolio allocator:
//   s_i = max(0, m_i)
//   u_i = s_i / max(sigma_i, volatility_floor)
//   B_t = max_i s_i  (when use_conviction_budget is true, else 1.0)
//   w*  = u / max(sum(u) / B_t, sqrt(max(u^T Sigma u, 0)) / target_volatility)
// Returns all zeros (100% cash) when all convictions are non-positive.
inline std::vector<double> allocate_bayesian_portfolio(
    std::span<const double> states,
    std::span<const double> volatility,
    std::span<const double> covariance_row_major,
    double target_volatility = 0.15,
    bool use_conviction_budget = false,
    double volatility_floor = 0.05) {
    const std::size_t n = states.size();
    std::vector<double> weights(n, 0.0);
    if (n == 0 || volatility.size() != n || covariance_row_major.size() != n * n) {
        return weights;
    }
    if (!std::isfinite(target_volatility) || target_volatility <= 0.0) {
        return weights;
    }

    const double vol_floor = (std::isfinite(volatility_floor) && volatility_floor > 0.0)
        ? volatility_floor
        : 1e-8;

    std::vector<double> raw(n, 0.0);
    double max_signal = 0.0;
    double raw_sum = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
        const double s = (std::isfinite(states[i]) && states[i] > 0.0) ? states[i] : 0.0;
        const double v = (std::isfinite(volatility[i]) && volatility[i] > vol_floor)
            ? volatility[i]
            : vol_floor;
        raw[i] = s / v;
        max_signal = std::max(max_signal, s);
        raw_sum += raw[i];
    }

    if (max_signal <= 0.0 || raw_sum <= 0.0) {
        return weights;
    }

    double port_var = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
        if (raw[i] == 0.0) continue;
        for (std::size_t j = 0; j < n; ++j) {
            if (raw[j] == 0.0) continue;
            const double cov = covariance_row_major[i * n + j];
            if (std::isfinite(cov)) {
                port_var += raw[i] * cov * raw[j];
            }
        }
    }
    const double risk = std::sqrt(std::max(port_var, 0.0));
    const double budget = use_conviction_budget ? std::clamp(max_signal, 0.0, 1.0) : 1.0;
    const double denom = std::max(raw_sum / budget, risk / target_volatility);
    if (!std::isfinite(denom) || denom <= 0.0) {
        return weights;
    }

    for (std::size_t i = 0; i < n; ++i) {
        weights[i] = raw[i] / denom;
    }
    return weights;
}

// Multi-asset entropy-triggered rebalance rule with explicit cash component:
//   p = [actual..., max(0, 1 - sum(actual))]
//   q = [target..., max(0, 1 - sum(target))]
// Returns true iff D_JS(p, q) in bits strictly exceeds threshold.
inline bool should_rebalance_jsd(
    std::span<const double> actual_weights,
    std::span<const double> target_weights,
    double threshold = 0.005) {
    if (actual_weights.size() != target_weights.size() || actual_weights.empty()) {
        return false;
    }
    const std::size_t n = actual_weights.size();
    std::vector<double> p(n + 1, 0.0);
    std::vector<double> q(n + 1, 0.0);
    double sum_p = 0.0;
    double sum_q = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
        p[i] = (std::isfinite(actual_weights[i]) && actual_weights[i] > 0.0) ? actual_weights[i] : 0.0;
        q[i] = (std::isfinite(target_weights[i]) && target_weights[i] > 0.0) ? target_weights[i] : 0.0;
        sum_p += p[i];
        sum_q += q[i];
    }
    p[n] = std::max(0.0, 1.0 - sum_p);
    q[n] = std::max(0.0, 1.0 - sum_q);
    return models::jensen_shannon_divergence_bits(p, q) > threshold;
}

} // namespace strategy::portfolio
