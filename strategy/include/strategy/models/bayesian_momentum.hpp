#pragma once

#include "strategy/types.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <span>

namespace strategy::models {

enum class EvidenceModel {
    Gaussian,
    StudentT,
};

enum class ConvictionSizing {
    Linear,      // m (or max(0, m) when long-only)
    Quadratic,   // sign(m) * m^2
    Information, // sign(m) * (1 - H(m))
    Posterior,   // Exact Bayesian posterior probability p = (1 + m) / 2 (or tempered logit gain)
};

struct BayesianMomentumConfig {
    double half_life = 90.0;   // Conviction half-life H in bars (rho = 2^(-1/H))
    double sensitivity = 0.05; // Evidence sensitivity beta > 0
    EvidenceModel evidence_model = EvidenceModel::Gaussian;
    double student_t_df = 5.0; // Degrees of freedom nu > 0 (Student-t evidence only)

    [[nodiscard]] Result<void> validate() const {
        if (!std::isfinite(half_life) || half_life <= 0.0) {
            return std::unexpected("BayesianMomentumConfig::half_life must be finite and > 0");
        }
        if (!std::isfinite(sensitivity) || sensitivity <= 0.0) {
            return std::unexpected("BayesianMomentumConfig::sensitivity must be finite and > 0");
        }
        if (!std::isfinite(student_t_df) || student_t_df <= 0.0) {
            return std::unexpected("BayesianMomentumConfig::student_t_df must be finite and > 0");
        }
        return {};
    }
};

// Bounded conviction combination (gyroaddition / relativistic velocity addition):
//   a (+) b = (a + b) / (1 + a * b)
inline double hyperbolic_add(double a, double b) noexcept {
    constexpr double kBound = 1.0 - 1e-15;
    const double ca = std::clamp(a, -1.0, 1.0);
    const double cb = std::clamp(b, -1.0, 1.0);
    const double denom = 1.0 + ca * cb;
    if (std::abs(denom) <= 1e-15) {
        return 0.0;
    }
    return std::clamp((ca + cb) / denom, -kBound, kBound);
}

// Binary Shannon entropy H(m) in bits of the hidden symmetric regime p = (1 + m) / 2.
inline double binary_entropy_bits(double m) noexcept {
    const double cm = std::clamp(m, -1.0, 1.0);
    const double p = 0.5 * (1.0 + cm);
    const double q = 0.5 * (1.0 - cm);
    double h = 0.0;
    if (p > 0.0) h -= p * std::log2(p);
    if (q > 0.0) h -= q * std::log2(q);
    return std::clamp(h, 0.0, 1.0);
}

// Information gain I(m) = 1 - H(m) = D_KL([(1+m)/2, (1-m)/2] || [1/2, 1/2]) in bits.
inline double information_gain_bits(double m) noexcept {
    return std::clamp(1.0 - binary_entropy_bits(m), 0.0, 1.0);
}

// Maps conviction m in [-1, 1] to directional sizing in [-1, 1] (or [0, 1] when long-only).
// For Posterior mode:
//   - Long-only:  sigma(gain * atanh(m)), which equals exact (1 + m) / 2 when gain == 2.0
//   - Long/short: tanh(0.5 * gain * atanh(m)), which equals m when gain == 2.0
inline double conviction_to_sizing(
    double m,
    ConvictionSizing mode,
    bool allow_short = false,
    double posterior_gain = 2.0) noexcept {
    if (!std::isfinite(m)) return 0.0;
    const double cm = std::clamp(m, -1.0, 1.0);
    if (mode == ConvictionSizing::Posterior) {
        const double gain = (std::isfinite(posterior_gain) && posterior_gain > 0.0)
            ? posterior_gain
            : 2.0;
        if (std::abs(gain - 2.0) <= 1e-12) {
            return allow_short ? cm : 0.5 * (cm + 1.0);
        }
        constexpr double kBound = 1.0 - 1e-15;
        const double log_odds = std::atanh(std::clamp(cm, -kBound, kBound));
        if (allow_short) {
            return std::tanh(0.5 * gain * log_odds);
        }
        const double x = std::clamp(gain * log_odds, -40.0, 40.0);
        return 1.0 / (1.0 + std::exp(-x));
    }

    if (!allow_short && cm <= 0.0) return 0.0;

    const double mag = std::abs(cm);
    double scaled = mag;
    switch (mode) {
        case ConvictionSizing::Linear:
            scaled = mag;
            break;
        case ConvictionSizing::Quadratic:
            scaled = mag * mag;
            break;
        case ConvictionSizing::Information:
            scaled = information_gain_bits(cm);
            break;
        case ConvictionSizing::Posterior:
            break;
    }
    return cm >= 0.0 ? scaled : -scaled;
}

// Discrete Shannon entropy H(w) in bits for a non-negative probability vector.
inline double distribution_entropy_bits(std::span<const double> weights) noexcept {
    double sum = 0.0;
    for (double w : weights) {
        if (std::isfinite(w) && w > 0.0) sum += w;
    }
    if (sum <= 0.0) return 0.0;

    double h = 0.0;
    for (double w : weights) {
        if (std::isfinite(w) && w > 0.0) {
            const double p = w / sum;
            h -= p * std::log2(p);
        }
    }
    return std::max(h, 0.0);
}

// Jensen-Shannon divergence D_JS(p, q) in bits:
//   D_JS(p, q) = H((p + q) / 2) - (H(p) + H(q)) / 2
// Equal to scipy.spatial.distance.jensenshannon(p, q, base=2) ** 2.
inline double jensen_shannon_divergence_bits(
    std::span<const double> p,
    std::span<const double> q) noexcept {
    if (p.size() != q.size() || p.empty()) return 0.0;

    double sum_p = 0.0;
    double sum_q = 0.0;
    for (std::size_t i = 0; i < p.size(); ++i) {
        if (std::isfinite(p[i]) && p[i] > 0.0) sum_p += p[i];
        if (std::isfinite(q[i]) && q[i] > 0.0) sum_q += q[i];
    }
    if (sum_p <= 0.0 || sum_q <= 0.0) return 0.0;

    double jsd = 0.0;
    for (std::size_t i = 0; i < p.size(); ++i) {
        const double pi = (std::isfinite(p[i]) && p[i] > 0.0) ? (p[i] / sum_p) : 0.0;
        const double qi = (std::isfinite(q[i]) && q[i] > 0.0) ? (q[i] / sum_q) : 0.0;
        const double mi = 0.5 * (pi + qi);
        if (mi > 0.0) jsd -= mi * std::log2(mi);
        if (pi > 0.0) jsd += 0.5 * pi * std::log2(pi);
        if (qi > 0.0) jsd += 0.5 * qi * std::log2(qi);
    }
    return std::max(jsd, 0.0);
}

// Single-asset JSD in bits including cash as an explicit component.
// For long-only weights in [0, 1], evaluates [w, 1 - w].
// For signed weights in [-1, 1], uses the 3-state simplex [max(w,0), max(-w,0), max(0,1-|w|)],
// which reduces identically to [w, 1 - w] whenever both weights are non-negative.
inline double two_asset_jsd_bits(double actual_weight, double target_weight) noexcept {
    if (!std::isfinite(actual_weight) || !std::isfinite(target_weight)) return 0.0;
    const double wa = std::clamp(actual_weight, -1.0, 1.0);
    const double wt = std::clamp(target_weight, -1.0, 1.0);
    const double p[3] = {
        std::max(wa, 0.0),
        std::max(-wa, 0.0),
        std::max(0.0, 1.0 - std::abs(wa)),
    };
    const double q[3] = {
        std::max(wt, 0.0),
        std::max(-wt, 0.0),
        std::max(0.0, 1.0 - std::abs(wt)),
    };
    return jensen_shannon_divergence_bits(p, q);
}

// Single-state symmetric two-regime Bayesian Markov filter in conviction space m_t in (-1, 1):
//   a = rho * m_{t-1},   rho = 2^(-1 / H)
//   b = evidence(z_t)
//   m_t = (a + b) / (1 + a * b)
// Allocation-free, constant-time, constant-memory.
class BayesianMomentum final {
public:
    explicit BayesianMomentum(BayesianMomentumConfig config = {}) noexcept
        : cfg_(config),
          persistence_(compute_persistence(config.half_life)) {}

    void reset() noexcept {
        state_ = 0.0;
        last_evidence_ = 0.0;
        updates_ = 0;
    }

    [[nodiscard]] double evidence(double z) const noexcept {
        if (!std::isfinite(z)) return 0.0;
        if (cfg_.evidence_model == EvidenceModel::StudentT) {
            const double nu = std::max(cfg_.student_t_df, 1e-12);
            const double a = z + cfg_.sensitivity;
            const double b = z - cfg_.sensitivity;
            const double num = nu + a * a;
            const double den = nu + b * b;
            return std::tanh(0.25 * (nu + 1.0) * std::log(num / den));
        }
        return std::tanh(cfg_.sensitivity * z);
    }

    double update(double z) noexcept {
        if (!std::isfinite(z)) return state_;
        const double a = persistence_ * state_;
        const double b = evidence(z);
        last_evidence_ = b;
        ++updates_;
        state_ = hyperbolic_add(a, b);
        return state_;
    }

    [[nodiscard]] const BayesianMomentumConfig& config() const noexcept { return cfg_; }
    [[nodiscard]] double state() const noexcept { return state_; }
    [[nodiscard]] double persistence() const noexcept { return persistence_; }
    [[nodiscard]] double sensitivity() const noexcept { return cfg_.sensitivity; }
    [[nodiscard]] double half_life() const noexcept { return cfg_.half_life; }
    [[nodiscard]] double last_evidence() const noexcept { return last_evidence_; }
    [[nodiscard]] std::uint64_t updates() const noexcept { return updates_; }
    [[nodiscard]] double probability_bull() const noexcept { return 0.5 * (state_ + 1.0); }
    [[nodiscard]] double log_odds() const noexcept {
        constexpr double kBound = 1.0 - 1e-15;
        return std::atanh(std::clamp(state_, -kBound, kBound));
    }
    [[nodiscard]] double entropy_bits() const noexcept { return binary_entropy_bits(state_); }
    [[nodiscard]] double information_gain_bits() const noexcept {
        return strategy::models::information_gain_bits(state_);
    }

    [[nodiscard]] static double compute_persistence(double half_life) noexcept {
        if (!std::isfinite(half_life) || half_life <= 0.0) return 0.0;
        return std::clamp(std::exp2(-1.0 / half_life), 0.0, 1.0);
    }

private:
    BayesianMomentumConfig cfg_{};
    double persistence_ = 0.0;
    double state_ = 0.0;
    double last_evidence_ = 0.0;
    std::uint64_t updates_ = 0;
};

} // namespace strategy::models
