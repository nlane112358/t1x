#include "strategy/indicator.hpp"

#include <algorithm>
#include <cmath>
#include <numeric>
#include <utility>

namespace strategy {

namespace {

double clamp_finite(double value, double bound) noexcept {
    if (!std::isfinite(value)) return 0.0;
    return std::clamp(value, -bound, bound);
}

double effective_bar_wap(const BarData& bar) noexcept {
    if (std::isfinite(bar.wap) && bar.wap > 0.0) {
        return bar.wap;
    }
    if (std::isfinite(bar.high) && std::isfinite(bar.low) && bar.high > 0.0 && bar.low > 0.0) {
        return (bar.high + bar.low + bar.close) / 3.0;
    }
    return bar.close;
}

} // namespace

// --- EmaSpreadIndicator ---

EmaSpreadIndicator::EmaSpreadIndicator(
    std::size_t fast_period,
    std::size_t slow_period,
    double clip,
    std::string custom_name)
    : fast_period_(std::max<std::size_t>(1, fast_period)),
      slow_period_(std::max<std::size_t>(fast_period_ + 1, slow_period)),
      clip_(clip > 0.0 ? clip : 3.0),
      name_(custom_name.empty()
          ? ("ema_spread_" + std::to_string(fast_period_) + "_" + std::to_string(slow_period_))
          : std::move(custom_name)) {}

void EmaSpreadIndicator::reset() {
    count_ = 0;
    fast_ema_ = 0.0;
    slow_ema_ = 0.0;
    prev_close_ = 0.0;
    ewma_diff_var_ = 0.0;
    current_.reset();
}

std::optional<double> EmaSpreadIndicator::update(const BarData& bar) {
    if (!std::isfinite(bar.close) || bar.close <= 0.0) return current_;

    const double alpha_fast = 2.0 / (static_cast<double>(fast_period_) + 1.0);
    const double alpha_slow = 2.0 / (static_cast<double>(slow_period_) + 1.0);

    if (count_ == 0) {
        fast_ema_ = bar.close;
        slow_ema_ = bar.close;
        prev_close_ = bar.close;
        ++count_;
        return std::nullopt;
    }

    const double diff = bar.close - prev_close_;
    prev_close_ = bar.close;
    ewma_diff_var_ = (count_ == 1)
        ? (diff * diff)
        : ((1.0 - alpha_slow) * ewma_diff_var_ + alpha_slow * (diff * diff));

    fast_ema_ = alpha_fast * bar.close + (1.0 - alpha_fast) * fast_ema_;
    slow_ema_ = alpha_slow * bar.close + (1.0 - alpha_slow) * slow_ema_;
    ++count_;

    if (count_ < slow_period_) {
        return std::nullopt;
    }

    const double scale = std::sqrt(std::max(ewma_diff_var_, 1e-12) * static_cast<double>(slow_period_) * 0.5);
    current_ = clamp_finite((fast_ema_ - slow_ema_) / scale, clip_);
    return current_;
}

// --- RocIndicator ---

RocIndicator::RocIndicator(
    std::size_t period,
    double clip,
    std::string custom_name)
    : period_(std::max<std::size_t>(1, period)),
      clip_(clip > 0.0 ? clip : 3.0),
      name_(custom_name.empty() ? ("roc_" + std::to_string(period_)) : std::move(custom_name)) {}

void RocIndicator::reset() {
    closes_.clear();
    ewma_ret_var_ = 0.0;
    current_.reset();
}

std::optional<double> RocIndicator::update(const BarData& bar) {
    if (!std::isfinite(bar.close) || bar.close <= 0.0) return current_;

    if (!closes_.empty()) {
        const double r1 = std::log(bar.close / closes_.back());
        const double alpha = 2.0 / (static_cast<double>(std::max<std::size_t>(period_, 10)) + 1.0);
        ewma_ret_var_ = (closes_.size() == 1)
            ? (r1 * r1)
            : ((1.0 - alpha) * ewma_ret_var_ + alpha * (r1 * r1));
    }

    closes_.push_back(bar.close);
    while (closes_.size() > period_ + 1) {
        closes_.pop_front();
    }

    if (closes_.size() < period_ + 1) {
        return std::nullopt;
    }

    const double rn = std::log(closes_.back() / closes_.front());
    const double denom = std::sqrt(std::max(ewma_ret_var_, 1e-12) * static_cast<double>(period_));
    current_ = clamp_finite(rn / denom, clip_);
    return current_;
}

// --- RsiIndicator ---

RsiIndicator::RsiIndicator(std::size_t period, std::string custom_name)
    : period_(std::max<std::size_t>(2, period)),
      name_(custom_name.empty() ? ("rsi_" + std::to_string(period_)) : std::move(custom_name)) {}

void RsiIndicator::reset() {
    diff_count_ = 0;
    prev_close_ = 0.0;
    avg_gain_ = 0.0;
    avg_loss_ = 0.0;
    current_.reset();
}

std::optional<double> RsiIndicator::update(const BarData& bar) {
    if (!std::isfinite(bar.close) || bar.close <= 0.0) return current_;

    if (prev_close_ <= 0.0) {
        prev_close_ = bar.close;
        return std::nullopt;
    }

    const double change = bar.close - prev_close_;
    prev_close_ = bar.close;
    const double gain = change > 0.0 ? change : 0.0;
    const double loss = change < 0.0 ? -change : 0.0;
    ++diff_count_;

    if (diff_count_ <= period_) {
        avg_gain_ += gain / static_cast<double>(period_);
        avg_loss_ += loss / static_cast<double>(period_);
        if (diff_count_ < period_) {
            return std::nullopt;
        }
    } else {
        const double p = static_cast<double>(period_);
        avg_gain_ = (avg_gain_ * (p - 1.0) + gain) / p;
        avg_loss_ = (avg_loss_ * (p - 1.0) + loss) / p;
    }

    double rsi = 50.0;
    if (avg_gain_ <= 1e-15 && avg_loss_ <= 1e-15) {
        rsi = 50.0;
    } else if (avg_loss_ <= 1e-15) {
        rsi = 100.0;
    } else {
        const double rs = avg_gain_ / avg_loss_;
        rsi = 100.0 - (100.0 / (1.0 + rs));
    }

    current_ = (rsi - 50.0) / 25.0; // [-2.0, +2.0]
    return current_;
}

// --- BollingerZScoreIndicator ---

BollingerZScoreIndicator::BollingerZScoreIndicator(
    std::size_t period,
    double clip,
    std::string custom_name)
    : period_(std::max<std::size_t>(2, period)),
      clip_(clip > 0.0 ? clip : 3.0),
      name_(custom_name.empty() ? ("bollinger_rev_" + std::to_string(period_)) : std::move(custom_name)) {}

void BollingerZScoreIndicator::reset() {
    closes_.clear();
    current_.reset();
}

std::optional<double> BollingerZScoreIndicator::update(const BarData& bar) {
    if (!std::isfinite(bar.close) || bar.close <= 0.0) return current_;

    closes_.push_back(bar.close);
    while (closes_.size() > period_) {
        closes_.pop_front();
    }
    if (closes_.size() < period_) {
        return std::nullopt;
    }

    const double n = static_cast<double>(closes_.size());
    const double mean = std::accumulate(closes_.begin(), closes_.end(), 0.0) / n;
    double sq_sum = 0.0;
    for (const double c : closes_) {
        const double d = c - mean;
        sq_sum += d * d;
    }
    const double std_dev = std::sqrt(sq_sum / n);
    if (std_dev <= 1e-12) {
        current_ = 0.0;
        return current_;
    }

    // Positive when oversold below mean; negative when stretched above mean.
    current_ = clamp_finite(-(bar.close - mean) / std_dev, clip_);
    return current_;
}

// --- VwapDeviationIndicator ---

VwapDeviationIndicator::VwapDeviationIndicator(
    std::size_t period,
    double clip,
    std::string custom_name)
    : period_(std::max<std::size_t>(2, period)),
      clip_(clip > 0.0 ? clip : 3.0),
      name_(custom_name.empty() ? ("vwap_rev_" + std::to_string(period_)) : std::move(custom_name)) {}

void VwapDeviationIndicator::reset() {
    window_.clear();
    current_.reset();
}

std::optional<double> VwapDeviationIndicator::update(const BarData& bar) {
    if (!std::isfinite(bar.close) || bar.close <= 0.0) return current_;

    window_.push_back(Sample{
        .close = bar.close,
        .wap = effective_bar_wap(bar),
        .volume = (std::isfinite(bar.volume) && bar.volume > 0.0) ? bar.volume : 0.0,
    });
    while (window_.size() > period_) {
        window_.pop_front();
    }
    if (window_.size() < period_) {
        return std::nullopt;
    }

    double pv_sum = 0.0;
    double v_sum = 0.0;
    double close_sum = 0.0;
    for (const auto& s : window_) {
        const double w = s.volume > 0.0 ? s.volume : 1.0;
        pv_sum += s.wap * w;
        v_sum += w;
        close_sum += s.close;
    }
    const double n = static_cast<double>(window_.size());
    const double vwap = pv_sum / std::max(v_sum, 1e-12);
    const double mean_close = close_sum / n;

    double var_sum = 0.0;
    for (const auto& s : window_) {
        const double d = s.close - mean_close;
        var_sum += d * d;
    }
    const double std_dev = std::sqrt(var_sum / n);
    if (std_dev <= 1e-12) {
        current_ = 0.0;
        return current_;
    }

    // Mean-reversion orientation: positive when trading below rolling VWAP.
    current_ = clamp_finite(-(bar.close - vwap) / std_dev, clip_);
    return current_;
}

Result<std::unique_ptr<Indicator>> create_indicator(const nlohmann::json& spec) {
    if (spec.is_string()) {
        return create_indicator(nlohmann::json{{"type", spec.get<std::string>()}});
    }
    if (!spec.is_object() || !spec.contains("type")) {
        return std::unexpected("indicator spec must be a string or object containing 'type'");
    }

    const std::string type = to_lower_ascii(spec.at("type").get<std::string>());
    const std::string custom_name = spec.value("name", std::string{});
    const double clip = spec.value("clip", 3.0);

    if (type == "ema_spread" || type == "ema") {
        const std::size_t fast = spec.value("fast_period", std::size_t{8});
        const std::size_t slow = spec.value("slow_period", std::size_t{21});
        if (fast < 1 || slow <= fast) {
            return std::unexpected("ema_spread requires 1 <= fast_period < slow_period");
        }
        return std::make_unique<EmaSpreadIndicator>(fast, slow, clip, custom_name);
    }
    if (type == "roc" || type == "momentum") {
        const std::size_t period = spec.value("period", std::size_t{10});
        if (period < 1) return std::unexpected("roc period must be >= 1");
        return std::make_unique<RocIndicator>(period, clip, custom_name);
    }
    if (type == "rsi") {
        const std::size_t period = spec.value("period", std::size_t{14});
        if (period < 2) return std::unexpected("rsi period must be >= 2");
        return std::make_unique<RsiIndicator>(period, custom_name);
    }
    if (type == "bollinger_z" || type == "bollinger" || type == "zscore") {
        const std::size_t period = spec.value("period", std::size_t{20});
        if (period < 2) return std::unexpected("bollinger_z period must be >= 2");
        return std::make_unique<BollingerZScoreIndicator>(period, clip, custom_name);
    }
    if (type == "vwap_dev" || type == "vwap") {
        const std::size_t period = spec.value("period", std::size_t{20});
        if (period < 2) return std::unexpected("vwap_dev period must be >= 2");
        return std::make_unique<VwapDeviationIndicator>(period, clip, custom_name);
    }

    return std::unexpected("unknown indicator type: '" + type + "'");
}

std::vector<std::unique_ptr<Indicator>> create_default_indicators() {
    std::vector<std::unique_ptr<Indicator>> out;
    out.reserve(5);
    out.push_back(std::make_unique<EmaSpreadIndicator>(8, 21, 3.0, "ema_trend"));
    out.push_back(std::make_unique<RocIndicator>(10, 3.0, "roc_mom"));
    out.push_back(std::make_unique<RsiIndicator>(14, "rsi_osc"));
    out.push_back(std::make_unique<BollingerZScoreIndicator>(20, 3.0, "bollinger_rev"));
    out.push_back(std::make_unique<VwapDeviationIndicator>(20, 3.0, "vwap_rev"));
    return out;
}

} // namespace strategy
