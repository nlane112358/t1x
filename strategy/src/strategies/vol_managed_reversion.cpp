#include "strategy/strategies/vol_managed_reversion.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <utility>

namespace strategy {

Result<void> VolManagedReversionConfig::validate() const {
    if (instance_id.empty()) {
        return std::unexpected("VolatilityManagedReversionStrategy 'id' must not be empty");
    }
    if (contract.con_id <= 0 && contract.symbol.empty()) {
        return std::unexpected(
            "VolatilityManagedReversionStrategy requires contract symbol or con_id");
    }
    if (!std::isfinite(bars_per_year) || bars_per_year <= 0.0) {
        return std::unexpected(
            "VolatilityManagedReversionStrategy 'bars_per_year' must be finite and > 0");
    }
    if (auto r = fast_filter.validate(); !r) return r;
    if (!std::isfinite(volatility_half_life) || volatility_half_life <= 0.0) {
        return std::unexpected(
            "VolatilityManagedReversionStrategy 'volatility_half_life' must be finite and > 0");
    }
    if (!std::isfinite(min_return_variance) || min_return_variance <= 0.0 ||
        !std::isfinite(max_return_variance) || max_return_variance < min_return_variance) {
        return std::unexpected("VolatilityManagedReversionStrategy variance bounds are invalid");
    }
    if (!std::isfinite(base_weight) || base_weight < 0.0) {
        return std::unexpected(
            "VolatilityManagedReversionStrategy 'base_weight' must be finite and >= 0");
    }
    if (!std::isfinite(reversion_gain) || reversion_gain < 0.0) {
        return std::unexpected(
            "VolatilityManagedReversionStrategy 'reversion_gain' must be finite and >= 0");
    }
    if (!std::isfinite(entry_oversold) || entry_oversold < 0.0 || entry_oversold >= 1.0) {
        return std::unexpected(
            "VolatilityManagedReversionStrategy 'entry_oversold' must be in [0, 1)");
    }
    if (!std::isfinite(max_signal) || max_signal <= 0.0) {
        return std::unexpected(
            "VolatilityManagedReversionStrategy 'max_signal' must be finite and > 0");
    }
    if (!std::isfinite(target_volatility) || target_volatility <= 0.0) {
        return std::unexpected(
            "VolatilityManagedReversionStrategy 'target_volatility' must be finite and > 0");
    }
    if (!std::isfinite(volatility_floor) || volatility_floor <= 0.0) {
        return std::unexpected(
            "VolatilityManagedReversionStrategy 'volatility_floor' must be finite and > 0");
    }
    if (!std::isfinite(max_weight) || max_weight <= 0.0) {
        return std::unexpected(
            "VolatilityManagedReversionStrategy 'max_weight' must be finite and > 0");
    }
    if (!std::isfinite(rebalance_band) || rebalance_band < 0.0) {
        return std::unexpected(
            "VolatilityManagedReversionStrategy 'rebalance_band' must be finite and >= 0");
    }
    if (!std::isfinite(min_trade_shares) || min_trade_shares < 0.0) {
        return std::unexpected(
            "VolatilityManagedReversionStrategy 'min_trade_shares' must be finite and >= 0");
    }
    if (!std::isfinite(limit_slippage_bps) || limit_slippage_bps < 0.0) {
        return std::unexpected(
            "VolatilityManagedReversionStrategy 'limit_slippage_bps' must be finite and >= 0");
    }
    return {};
}

VolatilityManagedReversionStrategy::VolatilityManagedReversionStrategy(
    VolManagedReversionConfig config)
    : config_(std::move(config)),
      fast_filter_(config_.fast_filter),
      volatility_(models::VolatilityConfig{
          .decay = config_.volatility_decay(),
          .bars_per_year = config_.bars_per_year,
          .min_samples = config_.min_volatility_samples,
          .min_variance = config_.min_return_variance,
          .max_variance = config_.max_return_variance,
      }) {}

Result<VolManagedReversionConfig> VolatilityManagedReversionStrategy::parse_config(
    const nlohmann::json& j) {
    if (!j.is_object()) {
        return std::unexpected("VolatilityManagedReversionStrategy config must be a JSON object");
    }

    VolManagedReversionConfig cfg{};
    cfg.instance_id = j.value("id", cfg.instance_id);
    if (j.contains("contract") && j.at("contract").is_object()) {
        cfg.contract = j.at("contract").get<ContractSpec>();
    } else if (j.contains("symbol")) {
        cfg.contract = ContractSpec::stock(
            j.at("symbol").get<std::string>(),
            j.value("exchange", std::string("SMART")),
            j.value("currency", std::string("USD")));
    }

    cfg.bar_size = j.value("bar_size", cfg.bar_size);
    cfg.warmup_duration = j.value("warmup_duration", cfg.warmup_duration);
    cfg.use_rth = j.value("use_rth", cfg.use_rth);
    cfg.bars_per_year = j.value("bars_per_year", cfg.bars_per_year);

    cfg.fast_filter.half_life = j.value("fast_half_life", cfg.fast_filter.half_life);
    cfg.fast_filter.sensitivity = j.value("fast_sensitivity", cfg.fast_filter.sensitivity);
    cfg.fast_filter.student_t_df = j.value("student_t_df", cfg.fast_filter.student_t_df);
    if (j.contains("evidence_model")) {
        const std::string ev = to_lower_ascii(j.at("evidence_model").get<std::string>());
        if (ev == "gaussian") {
            cfg.fast_filter.evidence_model = models::EvidenceModel::Gaussian;
        } else if (ev == "student_t" || ev == "studentt") {
            cfg.fast_filter.evidence_model = models::EvidenceModel::StudentT;
        } else {
            return std::unexpected(
                "unknown evidence_model '" + ev + "' (expected 'gaussian' or 'student_t')");
        }
    }

    cfg.volatility_half_life = j.value("volatility_half_life", cfg.volatility_half_life);
    cfg.min_volatility_samples = j.value("min_volatility_samples", cfg.min_volatility_samples);
    cfg.min_return_variance = j.value("min_return_variance", cfg.min_return_variance);
    cfg.max_return_variance = j.value("max_return_variance", cfg.max_return_variance);

    cfg.base_weight = j.value("base_weight", cfg.base_weight);
    cfg.reversion_gain = j.value("reversion_gain", cfg.reversion_gain);
    cfg.entry_oversold = j.value("entry_oversold", cfg.entry_oversold);
    cfg.max_signal = j.value("max_signal", cfg.max_signal);

    cfg.use_volatility_targeting =
        j.value("use_volatility_targeting", cfg.use_volatility_targeting);
    cfg.target_volatility = j.value("target_volatility", cfg.target_volatility);
    cfg.volatility_floor = j.value("volatility_floor", cfg.volatility_floor);
    cfg.max_weight = j.value("max_weight", cfg.max_weight);

    cfg.rebalance_band = j.value("rebalance_band", cfg.rebalance_band);
    cfg.min_trade_shares = j.value("min_trade_shares", cfg.min_trade_shares);

    if (j.contains("order_type")) {
        const std::string ot = to_upper_ascii(j.at("order_type").get<std::string>());
        if (ot == "MKT" || ot == "MARKET") {
            cfg.order_type = OrderType::Market;
        } else if (ot == "LMT" || ot == "LIMIT") {
            cfg.order_type = OrderType::Limit;
        } else {
            return std::unexpected(
                "unsupported order_type '" + ot + "' (expected 'MKT' or 'LMT')");
        }
    }
    cfg.limit_slippage_bps = j.value("limit_slippage_bps", cfg.limit_slippage_bps);
    cfg.record_history = j.value("record_history", cfg.record_history);

    if (auto valid = cfg.validate(); !valid) {
        return std::unexpected(valid.error());
    }
    return cfg;
}

Result<std::unique_ptr<Strategy>> VolatilityManagedReversionStrategy::from_json_config(
    const nlohmann::json& j) {
    auto cfg = parse_config(j);
    if (!cfg) return std::unexpected(cfg.error());
    return std::make_unique<VolatilityManagedReversionStrategy>(std::move(*cfg));
}

SubscriptionPlan VolatilityManagedReversionStrategy::subscriptions() const {
    return SubscriptionPlan{
        .contracts = {config_.contract},
        .bars = {{
            .contract = config_.contract,
            .duration = config_.warmup_duration,
            .bar_size = config_.bar_size,
            .what_to_show = "TRADES",
            .use_rth = config_.use_rth,
            .keep_up_to_date = true,
        }},
    };
}

void VolatilityManagedReversionStrategy::on_warmup_bars(
    StrategyContext& ctx,
    const ContractSpec&,
    std::span<const BarData> bars) {
    fast_filter_.reset();
    volatility_.reset();
    prev_close_.reset();
    last_bar_time_.reset();
    history_.clear();

    for (const auto& bar : bars) {
        step_bar(ctx, bar, /*allow_trading=*/false);
    }
}

void VolatilityManagedReversionStrategy::on_bar(StrategyContext& ctx, const BarEvent& event) {
    if (!event.closed) return;
    if (event.contract.con_id > 0 && config_.contract.con_id > 0 &&
        event.contract.con_id != config_.contract.con_id) {
        return;
    }
    step_bar(ctx, event.bar, /*allow_trading=*/true);
}

void VolatilityManagedReversionStrategy::step_bar(
    StrategyContext& ctx,
    const BarData& bar,
    bool allow_trading) {
    const double price = bar.close;
    if (!std::isfinite(price) || price <= 0.0) return;

    if (!bar.time.empty() && last_bar_time_.has_value() && bar.time == *last_bar_time_) {
        return;
    }
    if (!bar.time.empty()) {
        last_bar_time_ = bar.time;
    }

    VolManagedReversionSnapshot snap{};
    snap.time = bar.time;
    snap.close = price;
    snap.is_warmup = !allow_trading;

    // Strictly causal: normalize bar t's log return by PRIOR variance before updating variance.
    if (prev_close_.has_value()) {
        const double ret = std::log(price / *prev_close_);
        snap.log_return = ret;
        if (volatility_.has_variance()) {
            const double sigma_prev =
                std::max(volatility_.bar_volatility(), std::sqrt(config_.min_return_variance));
            if (sigma_prev > 0.0) {
                const double z = ret / sigma_prev;
                snap.z_score = z;
                (void)fast_filter_.update(z);
                snap.fast_evidence = fast_filter_.last_evidence();
            }
        }
    }
    prev_close_ = price;

    (void)volatility_.update(price);

    snap.fast_conviction = fast_filter_.state();
    snap.bar_volatility = volatility_.bar_volatility();
    snap.annual_volatility = volatility_.annualized();

    const auto acct = allow_trading ? ctx.account_summary() : std::nullopt;
    const bool portfolio_valid =
        acct.has_value() && acct->net_liquidation.has_value() &&
        std::isfinite(*acct->net_liquidation) && *acct->net_liquidation > 0.0;

    if (!allow_trading || !portfolio_valid) {
        if (config_.record_history) history_.push_back(std::move(snap));
        return;
    }

    const double equity = *acct->net_liquidation;
    const double current_shares = ctx.net_position(config_.contract);
    const double current_weight = (current_shares * price) / equity;
    snap.equity = equity;
    snap.current_shares = current_shares;
    snap.current_weight = current_weight;
    snap.target_shares = current_shares;

    if (!volatility_.ready() || !ctx.is_trading_ready()) {
        if (config_.record_history) history_.push_back(std::move(snap));
        return;
    }

    const double boost =
        config_.reversion_gain * std::max(0.0, -snap.fast_conviction - config_.entry_oversold);
    const double signal = std::min(config_.base_weight + boost, config_.max_signal);
    const double vol_scale = config_.use_volatility_targeting
        ? (config_.target_volatility / std::max(snap.annual_volatility, config_.volatility_floor))
        : 1.0;
    const double target_weight = std::clamp(signal * vol_scale, 0.0, config_.max_weight);

    snap.dip_boost = boost;
    snap.signal = signal;
    snap.vol_scale = vol_scale;
    snap.target_weight = target_weight;

    const bool full_exit =
        (target_weight <= 1e-12 && std::abs(current_shares) > 1e-12);
    const double threshold = config_.rebalance_band * config_.max_weight;
    if (!full_exit && std::abs(target_weight - current_weight) <= threshold) {
        if (config_.record_history) history_.push_back(std::move(snap));
        return;
    }

    const double raw_shares = (equity * target_weight) / price;
    const double target_shares = std::trunc(raw_shares + (raw_shares >= 0.0 ? 1e-9 : -1e-9));
    const double delta_shares = target_shares - current_shares;
    const bool flatten_now = (std::abs(target_shares) <= 1e-12 && std::abs(current_shares) > 1e-12);

    snap.target_shares = target_shares;
    snap.delta_shares = delta_shares;

    if ((flatten_now || std::abs(delta_shares) >= std::max(config_.min_trade_shares, 1.0)) &&
        std::abs(delta_shares) > 1e-12) {
        if (ctx.has_working_orders(
                config_.contract,
                /*only_this_strategy=*/true,
                /*include_exit_legs=*/false)) {
            if (auto cancelled = ctx.cancel_strategy_orders(); !cancelled) {
                spdlog::warn(
                    "[{}] failed to cancel stale working orders: {}",
                    config_.instance_id,
                    cancelled.error());
                if (config_.record_history) history_.push_back(std::move(snap));
                return;
            }
        }

        const Side side = delta_shares > 0.0 ? Side::Buy : Side::Sell;
        OrderBuilder builder(side, config_.contract, std::abs(delta_shares));
        builder.tif(TimeInForce::Day);
        if (config_.order_type == OrderType::Market) {
            builder.market();
        } else {
            const double slip = config_.limit_slippage_bps / 10000.0;
            const double raw_px = (side == Side::Buy)
                ? price * (1.0 + slip)
                : price * (1.0 - slip);
            builder.limit(ctx.round_to_min_tick(raw_px, config_.contract));
        }

        if (auto res = ctx.submit_order(builder.build()); !res) {
            spdlog::warn(
                "[{}] VolatilityManagedReversion order rejected: {}",
                config_.instance_id,
                res.error());
        } else {
            snap.traded = true;
        }
    }

    if (config_.record_history) history_.push_back(std::move(snap));
}

} // namespace strategy
