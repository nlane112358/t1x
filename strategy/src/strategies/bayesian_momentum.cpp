#include "strategy/strategies/bayesian_momentum.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <utility>

namespace strategy {

Result<void> BayesianMomentumStrategyConfig::validate() const {
    if (instance_id.empty()) {
        return std::unexpected("BayesianMomentumStrategy 'id' must not be empty");
    }
    if (contract.con_id <= 0 && contract.symbol.empty()) {
        return std::unexpected("BayesianMomentumStrategy requires contract symbol or con_id");
    }
    if (!std::isfinite(bars_per_year) || bars_per_year <= 0.0) {
        return std::unexpected("BayesianMomentumStrategy 'bars_per_year' must be finite and > 0");
    }
    if (auto r = momentum.validate(); !r) return r;
    if (volatility_decay_override.has_value()) {
        const double d = *volatility_decay_override;
        if (!std::isfinite(d) || d < 0.0 || d >= 1.0) {
            return std::unexpected("BayesianMomentumStrategy 'volatility_decay' must be in [0, 1)");
        }
    } else if (!std::isfinite(volatility_half_life) || volatility_half_life <= 0.0) {
        return std::unexpected(
            "BayesianMomentumStrategy 'volatility_half_life' must be finite and > 0");
    }
    if (!std::isfinite(min_return_variance) || min_return_variance <= 0.0 ||
        !std::isfinite(max_return_variance) || max_return_variance < min_return_variance) {
        return std::unexpected("BayesianMomentumStrategy variance bounds are invalid");
    }
    if (!std::isfinite(target_volatility) || target_volatility <= 0.0) {
        return std::unexpected(
            "BayesianMomentumStrategy 'target_volatility' must be finite and > 0");
    }
    if (!std::isfinite(volatility_floor) || volatility_floor <= 0.0) {
        return std::unexpected(
            "BayesianMomentumStrategy 'volatility_floor' must be finite and > 0");
    }
    if (!std::isfinite(max_weight) || max_weight <= 0.0) {
        return std::unexpected("BayesianMomentumStrategy 'max_weight' must be finite and > 0");
    }
    if (!std::isfinite(posterior_gain) || posterior_gain <= 0.0) {
        return std::unexpected(
            "BayesianMomentumStrategy 'posterior_gain' must be finite and > 0");
    }
    if (entry_conviction.has_value() != exit_conviction.has_value()) {
        return std::unexpected(
            "BayesianMomentumStrategy requires both entry_conviction and exit_conviction when using hysteresis");
    }
    if (entry_conviction.has_value() && exit_conviction.has_value()) {
        if (!std::isfinite(*entry_conviction) || !std::isfinite(*exit_conviction) ||
            *exit_conviction > *entry_conviction) {
            return std::unexpected(
                "BayesianMomentumStrategy requires finite exit_conviction <= entry_conviction");
        }
    }
    if (rebalance_every_bars == 0) {
        return std::unexpected(
            "BayesianMomentumStrategy 'rebalance_every_bars' must be >= 1");
    }
    if (!std::isfinite(jsd_threshold) || jsd_threshold < 0.0) {
        return std::unexpected("BayesianMomentumStrategy 'jsd_threshold' must be finite and >= 0");
    }
    if (!std::isfinite(emergency_exit_conviction) || emergency_exit_conviction < 0.0) {
        return std::unexpected(
            "BayesianMomentumStrategy 'emergency_exit_conviction' must be finite and >= 0");
    }
    if (!std::isfinite(min_trade_shares) || min_trade_shares < 0.0) {
        return std::unexpected(
            "BayesianMomentumStrategy 'min_trade_shares' must be finite and >= 0");
    }
    if (!std::isfinite(limit_slippage_bps) || limit_slippage_bps < 0.0) {
        return std::unexpected(
            "BayesianMomentumStrategy 'limit_slippage_bps' must be finite and >= 0");
    }
    return {};
}

BayesianMomentumStrategy::BayesianMomentumStrategy(BayesianMomentumStrategyConfig config)
    : config_(std::move(config)),
      model_(config_.momentum),
      volatility_(models::VolatilityConfig{
          .decay = config_.effective_volatility_decay(),
          .bars_per_year = config_.bars_per_year,
          .min_samples = config_.min_volatility_samples,
          .min_variance = config_.min_return_variance,
          .max_variance = config_.max_return_variance,
      }) {}

Result<BayesianMomentumStrategyConfig> BayesianMomentumStrategy::parse_config(
    const nlohmann::json& j) {
    if (!j.is_object()) {
        return std::unexpected("BayesianMomentumStrategy config must be a JSON object");
    }

    BayesianMomentumStrategyConfig cfg{};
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

    cfg.momentum.half_life = j.value("half_life", cfg.momentum.half_life);
    if (j.contains("persistence")) {
        const double rho = j.at("persistence").get<double>();
        if (!std::isfinite(rho) || rho <= 0.0 || rho >= 1.0) {
            return std::unexpected("BayesianMomentumStrategy 'persistence' must be in (0, 1)");
        }
        cfg.momentum.half_life = -1.0 / std::log2(rho);
    }
    cfg.momentum.sensitivity = j.value("sensitivity", cfg.momentum.sensitivity);
    cfg.momentum.student_t_df = j.value("student_t_df", cfg.momentum.student_t_df);
    if (j.contains("evidence_model")) {
        const std::string ev = to_lower_ascii(j.at("evidence_model").get<std::string>());
        if (ev == "gaussian") {
            cfg.momentum.evidence_model = models::EvidenceModel::Gaussian;
        } else if (ev == "student_t" || ev == "studentt") {
            cfg.momentum.evidence_model = models::EvidenceModel::StudentT;
        } else {
            return std::unexpected(
                "unknown evidence_model '" + ev + "' (expected 'gaussian' or 'student_t')");
        }
    }

    cfg.volatility_half_life = j.value("volatility_half_life", cfg.volatility_half_life);
    if (j.contains("volatility_decay") && !j.at("volatility_decay").is_null()) {
        cfg.volatility_decay_override = j.at("volatility_decay").get<double>();
    }
    cfg.min_volatility_samples = j.value("min_volatility_samples", cfg.min_volatility_samples);
    cfg.min_return_variance = j.value("min_return_variance", cfg.min_return_variance);
    cfg.max_return_variance = j.value("max_return_variance", cfg.max_return_variance);

    if (j.contains("sizing")) {
        const std::string s = to_lower_ascii(j.at("sizing").get<std::string>());
        if (s == "linear") {
            cfg.sizing = models::ConvictionSizing::Linear;
        } else if (s == "quadratic") {
            cfg.sizing = models::ConvictionSizing::Quadratic;
        } else if (s == "information") {
            cfg.sizing = models::ConvictionSizing::Information;
        } else if (s == "posterior") {
            cfg.sizing = models::ConvictionSizing::Posterior;
        } else {
            return std::unexpected(
                "unknown sizing '" + s +
                "' (expected 'linear', 'quadratic', 'information', or 'posterior')");
        }
    }

    cfg.posterior_gain = j.value("posterior_gain", cfg.posterior_gain);
    cfg.use_volatility_targeting =
        j.value("use_volatility_targeting", cfg.use_volatility_targeting);
    cfg.target_volatility = j.value("target_volatility", cfg.target_volatility);
    cfg.volatility_floor = j.value("volatility_floor", cfg.volatility_floor);
    cfg.max_weight = j.value("max_weight", cfg.max_weight);
    cfg.allow_short = j.value("allow_short", cfg.allow_short);

    if (j.contains("entry_conviction") && !j.at("entry_conviction").is_null()) {
        cfg.entry_conviction = j.at("entry_conviction").get<double>();
    }
    if (j.contains("exit_conviction") && !j.at("exit_conviction").is_null()) {
        cfg.exit_conviction = j.at("exit_conviction").get<double>();
    }

    cfg.rebalance_every_bars = j.value("rebalance_every_bars", cfg.rebalance_every_bars);
    cfg.jsd_threshold = j.value("jsd_threshold", cfg.jsd_threshold);
    cfg.min_trade_shares = j.value("min_trade_shares", cfg.min_trade_shares);
    cfg.bypass_jsd_on_exit = j.value("bypass_jsd_on_exit", cfg.bypass_jsd_on_exit);
    cfg.emergency_exit_conviction =
        j.value("emergency_exit_conviction", cfg.emergency_exit_conviction);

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

Result<std::unique_ptr<Strategy>> BayesianMomentumStrategy::from_json_config(
    const nlohmann::json& j) {
    auto cfg = parse_config(j);
    if (!cfg) return std::unexpected(cfg.error());
    return std::make_unique<BayesianMomentumStrategy>(std::move(*cfg));
}

SubscriptionPlan BayesianMomentumStrategy::subscriptions() const {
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

void BayesianMomentumStrategy::on_warmup_bars(
    StrategyContext& ctx,
    const ContractSpec&,
    std::span<const BarData> bars) {
    model_.reset();
    volatility_.reset();
    prev_close_.reset();
    last_bar_time_.reset();
    hysteresis_active_ = false;
    trading_bar_index_ = 0;
    history_.clear();

    for (const auto& bar : bars) {
        step_bar(ctx, bar, /*allow_trading=*/false);
    }
}

void BayesianMomentumStrategy::on_bar(StrategyContext& ctx, const BarEvent& event) {
    if (!event.closed) return;
    if (event.contract.con_id > 0 && config_.contract.con_id > 0 &&
        event.contract.con_id != config_.contract.con_id) {
        return;
    }
    step_bar(ctx, event.bar, /*allow_trading=*/true);
}

void BayesianMomentumStrategy::step_bar(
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

    BayesianMomentumSnapshot snap{};
    snap.time = bar.time;
    snap.close = price;
    snap.is_warmup = !allow_trading;

    // Strictly causal order: compute return -> normalize by PRIOR vol -> update conviction -> update vol.
    if (prev_close_.has_value()) {
        const double ret = std::log(price / *prev_close_);
        snap.log_return = ret;

        const bool prior_vol_ready = volatility_.has_variance();
        const double sigma_prev = prior_vol_ready
            ? std::max(volatility_.bar_volatility(), std::sqrt(config_.min_return_variance))
            : 0.0;

        if (prior_vol_ready && sigma_prev > 0.0) {
            const double z = ret / sigma_prev;
            snap.z_score = z;
            (void)model_.update(z);
            snap.evidence = model_.last_evidence();
        }
    }
    prev_close_ = price;

    (void)volatility_.update(price);

    snap.conviction = model_.state();
    snap.entropy_bits = model_.entropy_bits();
    snap.information_gain_bits = model_.information_gain_bits();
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

    // Maintain optional Schmitt-trigger hysteresis state on every bar.
    if (config_.entry_conviction.has_value() && config_.exit_conviction.has_value()) {
        if (hysteresis_active_) {
            if (snap.conviction < *config_.exit_conviction) {
                hysteresis_active_ = false;
            }
        } else if (snap.conviction > *config_.entry_conviction) {
            hysteresis_active_ = true;
        }
    }

    if (!volatility_.ready() || !ctx.is_trading_ready()) {
        if (config_.record_history) history_.push_back(std::move(snap));
        return;
    }

    const std::size_t bar_idx = trading_bar_index_++;
    const bool schedule_allows_trade = (bar_idx % config_.rebalance_every_bars == 0);

    double sized = models::conviction_to_sizing(
        snap.conviction, config_.sizing, config_.allow_short, config_.posterior_gain);
    if (config_.entry_conviction.has_value() && config_.exit_conviction.has_value() &&
        !config_.allow_short && !hysteresis_active_) {
        sized = 0.0;
    }
    const double vol_scale = config_.use_volatility_targeting
        ? (config_.target_volatility / std::max(snap.annual_volatility, config_.volatility_floor))
        : 1.0;
    const double lower = config_.allow_short ? -config_.max_weight : 0.0;
    const double target_weight = std::clamp(sized * vol_scale, lower, config_.max_weight);
    const double jsd = models::two_asset_jsd_bits(current_weight, target_weight);
    const bool is_exit_to_flat =
        (std::abs(target_weight) <= 1e-12 && std::abs(current_shares) > 1e-12);
    const bool urgent_exit =
        config_.bypass_jsd_on_exit && is_exit_to_flat &&
        ((current_shares > 0.0 && snap.conviction <= -config_.emergency_exit_conviction) ||
         (current_shares < 0.0 && snap.conviction >= config_.emergency_exit_conviction));

    snap.vol_scale = vol_scale;
    snap.target_weight = target_weight;
    snap.jsd_bits = jsd;
    snap.is_exit_to_flat = is_exit_to_flat;

    const bool trigger = (schedule_allows_trade && jsd > config_.jsd_threshold) || urgent_exit;
    if (!trigger) {
        if (config_.record_history) history_.push_back(std::move(snap));
        return;
    }

    const double raw_shares = (equity * target_weight) / price;
    const double target_shares = std::trunc(raw_shares + (raw_shares >= 0.0 ? 1e-9 : -1e-9));
    const double delta_shares = target_shares - current_shares;
    const bool full_flatten =
        (std::abs(target_shares) <= 1e-12 && std::abs(current_shares) > 1e-12);

    snap.target_shares = target_shares;
    snap.delta_shares = delta_shares;

    const bool should_trade =
        full_flatten || (std::abs(delta_shares) >= std::max(config_.min_trade_shares, 1.0));
    if (should_trade && std::abs(delta_shares) > 1e-12) {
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
        const double qty = std::abs(delta_shares);
        OrderBuilder builder(side, config_.contract, qty);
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
                "[{}] BayesianMomentum rebalance order rejected: {}",
                config_.instance_id,
                res.error());
        } else {
            snap.traded = true;
        }
    }

    if (config_.record_history) history_.push_back(std::move(snap));
}

} // namespace strategy
