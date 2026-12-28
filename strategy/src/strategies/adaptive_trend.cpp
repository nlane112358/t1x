#include "strategy/strategies/adaptive_trend.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <numeric>
#include <utility>

namespace strategy {

namespace {

double sma_of_tail(const std::deque<double>& values, std::size_t period) noexcept {
    const auto start = values.end() - static_cast<std::ptrdiff_t>(period);
    return std::accumulate(start, values.end(), 0.0) / static_cast<double>(period);
}

} // namespace

Result<void> AdaptiveTrendConfig::validate() const {
    if (instance_id.empty()) {
        return std::unexpected("AdaptiveTrendStrategy 'id' must not be empty");
    }
    if (contract.con_id <= 0 && contract.symbol.empty()) {
        return std::unexpected("AdaptiveTrendStrategy requires contract symbol or con_id");
    }
    if (!std::isfinite(bars_per_year) || bars_per_year <= 0.0) {
        return std::unexpected("AdaptiveTrendStrategy 'bars_per_year' must be finite and > 0");
    }
    if (sma_fast_period < 1 || sma_slow_period <= sma_fast_period) {
        return std::unexpected("AdaptiveTrendStrategy requires 1 <= sma_fast_period < sma_slow_period");
    }
    if (rebalance_every_bars == 0) {
        return std::unexpected("AdaptiveTrendStrategy 'rebalance_every_bars' must be >= 1");
    }
    if (fixed_position_qty.has_value() &&
        (!std::isfinite(*fixed_position_qty) || *fixed_position_qty <= 0.0)) {
        return std::unexpected("AdaptiveTrendStrategy 'fixed_position_qty' must be finite and > 0");
    }
    if (!std::isfinite(limit_slippage_bps) || limit_slippage_bps < 0.0) {
        return std::unexpected("AdaptiveTrendStrategy 'limit_slippage_bps' must be finite and >= 0");
    }
    if (auto r = kalman.validate(); !r) return r;
    if (use_ensemble) {
        if (auto r = ensemble.validate(); !r) return r;
    }
    if (auto r = volatility.validate(); !r) return r;
    if (use_dual_volatility &&
        (!std::isfinite(fast_volatility_decay) || fast_volatility_decay < 0.0 || fast_volatility_decay >= 1.0)) {
        return std::unexpected("AdaptiveTrendStrategy 'fast_volatility_decay' must be in [0, 1)");
    }
    if (auto r = drawdown.validate(); !r) return r;
    if (auto r = allocation.validate(); !r) return r;
    if (auto r = rebalance.validate(); !r) return r;
    return {};
}

AdaptiveTrendStrategy::AdaptiveTrendStrategy(AdaptiveTrendConfig config)
    : config_(std::move(config)),
      model_(config_.kalman),
      ensemble_(config_.ensemble),
      volatility_(config_.volatility),
      fast_volatility_(models::VolatilityConfig{
          .decay = config_.fast_volatility_decay,
          .bars_per_year = config_.volatility.bars_per_year,
          .min_samples = config_.volatility.min_samples,
          .min_variance = config_.volatility.min_variance,
          .max_variance = config_.volatility.max_variance,
      }),
      drawdown_(config_.drawdown),
      allocator_(config_.allocation),
      rebalancer_(config_.rebalance) {}

Result<AdaptiveTrendConfig> AdaptiveTrendStrategy::parse_config(const nlohmann::json& j) {
    if (!j.is_object()) {
        return std::unexpected("AdaptiveTrendStrategy config must be a JSON object");
    }

    AdaptiveTrendConfig cfg{};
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
    cfg.volatility.bars_per_year = cfg.bars_per_year;

    if (j.contains("signal_source")) {
        const std::string src = to_lower_ascii(j.at("signal_source").get<std::string>());
        if (src == "kalman") {
            cfg.signal_source = AdaptiveSignalSource::Kalman;
        } else if (src == "sma") {
            cfg.signal_source = AdaptiveSignalSource::Sma;
        } else {
            return std::unexpected("unknown signal_source '" + src + "' (expected 'kalman' or 'sma')");
        }
    }
    cfg.sma_fast_period = j.value("sma_fast_period", cfg.sma_fast_period);
    cfg.sma_slow_period = j.value("sma_slow_period", cfg.sma_slow_period);

    // Kalman filter fields
    cfg.kalman.trend_decay = j.value("trend_decay", cfg.kalman.trend_decay);
    cfg.kalman.adaptive_noise = j.value("adaptive_noise", cfg.kalman.adaptive_noise);
    cfg.kalman.level_process_noise = j.value("level_process_noise", cfg.kalman.level_process_noise);
    cfg.kalman.velocity_process_noise = j.value("velocity_process_noise", cfg.kalman.velocity_process_noise);
    cfg.kalman.measurement_noise_scale = j.value("measurement_noise_scale", cfg.kalman.measurement_noise_scale);
    cfg.kalman.measurement_noise = j.value("measurement_noise", cfg.kalman.measurement_noise);
    cfg.kalman.min_measurement_noise = j.value("min_measurement_noise", cfg.kalman.min_measurement_noise);
    cfg.kalman.max_measurement_noise = j.value("max_measurement_noise", cfg.kalman.max_measurement_noise);
    cfg.kalman.min_return_variance = j.value("min_return_variance", cfg.kalman.min_return_variance);
    cfg.kalman.max_return_variance = j.value("max_return_variance", cfg.kalman.max_return_variance);
    cfg.kalman.initial_level_variance = j.value("initial_level_variance", cfg.kalman.initial_level_variance);
    cfg.kalman.initial_velocity_variance =
        j.value("initial_velocity_variance", cfg.kalman.initial_velocity_variance);
    cfg.kalman.shock_z_threshold = j.value("shock_z_threshold", cfg.kalman.shock_z_threshold);
    cfg.kalman.calibration_ewma_alpha = j.value("calibration_ewma_alpha", cfg.kalman.calibration_ewma_alpha);
    cfg.kalman.min_updates = j.value("min_kalman_updates", cfg.kalman.min_updates);

    // Volatility fields
    cfg.volatility.decay = j.value("volatility_decay", cfg.volatility.decay);
    cfg.volatility.min_samples = j.value("min_volatility_samples", cfg.volatility.min_samples);
    cfg.volatility.min_variance = j.value("min_return_variance", cfg.volatility.min_variance);
    cfg.volatility.max_variance = j.value("max_return_variance", cfg.volatility.max_variance);
    cfg.use_ensemble = j.value("use_ensemble", cfg.use_ensemble);
    cfg.use_dual_volatility = j.value("use_dual_volatility", cfg.use_dual_volatility);
    cfg.fast_volatility_decay = j.value("fast_volatility_decay", cfg.fast_volatility_decay);
    cfg.shock_cooldown_bars = j.value("shock_cooldown_bars", cfg.shock_cooldown_bars);

    // Drawdown & allocation fields
    const double max_dd = j.value("max_drawdown", cfg.allocation.max_drawdown);
    cfg.drawdown.max_drawdown = max_dd;
    cfg.allocation.max_drawdown = max_dd;
    const bool use_dd = j.value("use_drawdown_scaling", cfg.allocation.use_drawdown_scaling);
    cfg.drawdown.enabled = use_dd;
    cfg.allocation.use_drawdown_scaling = use_dd;
    cfg.drawdown.halt_at_max_drawdown = j.value("halt_at_max_drawdown", cfg.drawdown.halt_at_max_drawdown);
    cfg.drawdown.cooldown_bars = j.value("drawdown_cooldown_bars", cfg.drawdown.cooldown_bars);
    cfg.drawdown.recovery_risk_scale = j.value("recovery_risk_scale", cfg.drawdown.recovery_risk_scale);
    cfg.drawdown.recovery_ramp_bars = j.value("recovery_ramp_bars", cfg.drawdown.recovery_ramp_bars);

    cfg.allocation.target_volatility = j.value("target_volatility", cfg.allocation.target_volatility);
    cfg.allocation.volatility_floor = j.value("volatility_floor", cfg.allocation.volatility_floor);
    cfg.allocation.max_weight = j.value("max_weight", cfg.allocation.max_weight);
    cfg.allocation.signal_scale = j.value("signal_scale", cfg.allocation.signal_scale);
    cfg.allocation.allow_short = j.value("allow_short", cfg.allocation.allow_short);
    cfg.allocation.use_volatility_targeting =
        j.value("use_volatility_targeting", cfg.allocation.use_volatility_targeting);
    cfg.allocation.signal_bias = j.value("signal_bias", cfg.allocation.signal_bias);
    if (j.contains("signal_mapping")) {
        const std::string sm = to_lower_ascii(j.at("signal_mapping").get<std::string>());
        if (sm == "tanh") {
            cfg.allocation.signal_mapping = portfolio::SignalMapping::Tanh;
        } else if (sm == "cdf" || sm == "gaussian_cdf" || sm == "bayes") {
            cfg.allocation.signal_mapping = portfolio::SignalMapping::GaussianCdf;
        } else if (sm == "asym_cdf" || sm == "asym_bayes") {
            cfg.allocation.signal_mapping = portfolio::SignalMapping::AsymmetricCdf;
        } else {
            return std::unexpected("unknown signal_mapping '" + sm + "'");
        }
    }

    // Rebalancer fields
    cfg.rebalance.rebalance_band = j.value("rebalance_band", cfg.rebalance.rebalance_band);
    cfg.rebalance.adjustment_rate = j.value("adjustment_rate", cfg.rebalance.adjustment_rate);
    cfg.rebalance.min_trade_shares = j.value("min_trade_shares", cfg.rebalance.min_trade_shares);
    cfg.rebalance.emergency_reduction_ratio =
        j.value("emergency_reduction_ratio", cfg.rebalance.emergency_reduction_ratio);
    cfg.rebalance.shock_suspend_increases =
        j.value("shock_suspend_increases", cfg.rebalance.shock_suspend_increases);

    cfg.rebalance_every_bars = j.value("rebalance_every_bars", cfg.rebalance_every_bars);
    if (j.contains("fixed_position_qty") && !j.at("fixed_position_qty").is_null()) {
        cfg.fixed_position_qty = j.at("fixed_position_qty").get<double>();
    }
    cfg.use_quote_spread_noise = j.value("use_quote_spread_noise", cfg.use_quote_spread_noise);
    cfg.limit_slippage_bps = j.value("limit_slippage_bps", cfg.limit_slippage_bps);
    cfg.record_history = j.value("record_history", cfg.record_history);

    if (j.contains("order_type")) {
        auto parsed_ot = parse_order_type(j.at("order_type").get<std::string>());
        if (!parsed_ot) return std::unexpected(parsed_ot.error());
        cfg.order_type = *parsed_ot;
    }

    if (auto valid = cfg.validate(); !valid) {
        return std::unexpected(valid.error());
    }
    return cfg;
}

Result<std::unique_ptr<Strategy>> AdaptiveTrendStrategy::from_json_config(const nlohmann::json& j) {
    auto cfg = parse_config(j);
    if (!cfg) return std::unexpected(cfg.error());
    return std::make_unique<AdaptiveTrendStrategy>(std::move(*cfg));
}

SubscriptionPlan AdaptiveTrendStrategy::subscriptions() const {
    SubscriptionPlan plan{};
    plan.contracts.push_back(config_.contract);
    plan.bars.push_back(BarSubscription{
        .contract = config_.contract,
        .duration = config_.warmup_duration,
        .bar_size = config_.bar_size,
        .what_to_show = "TRADES",
        .use_rth = config_.use_rth,
        .keep_up_to_date = true,
        .emit_on_bar_close = true,
        .max_history = 512,
    });
    return plan;
}

std::optional<double> AdaptiveTrendStrategy::compute_sma_signal() const noexcept {
    if (sma_closes_.size() < config_.sma_slow_period) {
        return std::nullopt;
    }
    const double fast = sma_of_tail(sma_closes_, config_.sma_fast_period);
    const double slow = sma_of_tail(sma_closes_, config_.sma_slow_period);
    if (fast > slow) return 1.0;
    if (fast < slow) return config_.allocation.allow_short ? -1.0 : 0.0;
    return 0.0;
}

std::optional<double> AdaptiveTrendStrategy::quote_spread_rel(const StrategyContext& ctx) const noexcept {
    if (!config_.use_quote_spread_noise) return std::nullopt;
    const auto q = ctx.latest_quote(config_.contract.normalized_symbol());
    if (!q.has_value() || !q->bid.has_value() || !q->ask.has_value()) {
        return std::nullopt;
    }
    const double bid = *q->bid;
    const double ask = *q->ask;
    if (!std::isfinite(bid) || !std::isfinite(ask) || bid <= 0.0 || ask < bid) {
        return std::nullopt;
    }
    const double mid = 0.5 * (bid + ask);
    const double rel = (ask - bid) / mid;
    return (std::isfinite(rel) && rel >= 0.0) ? std::optional<double>{rel} : std::nullopt;
}

void AdaptiveTrendStrategy::on_warmup_bars(
    StrategyContext& ctx,
    const ContractSpec&,
    std::span<const BarData> bars) {
    model_.reset();
    ensemble_.reset();
    volatility_.reset();
    fast_volatility_.reset();
    drawdown_.reset();
    sma_closes_.clear();
    last_bar_time_.reset();
    trading_bar_index_ = 0;
    shock_cooldown_remaining_ = 0;
    history_.clear();

    for (const auto& bar : bars) {
        step_bar(ctx, bar, /*allow_trading=*/false);
    }
}

void AdaptiveTrendStrategy::on_bar(StrategyContext& ctx, const BarEvent& event) {
    if (!event.closed) return;
    if (event.contract.con_id > 0 && config_.contract.con_id > 0 &&
        event.contract.con_id != config_.contract.con_id) {
        return;
    }
    step_bar(ctx, event.bar, /*allow_trading=*/true);
}

void AdaptiveTrendStrategy::step_bar(
    StrategyContext& ctx,
    const BarData& bar,
    bool allow_trading) {
    const double price = bar.close;
    if (!std::isfinite(price) || price <= 0.0) return;

    // Replay guard: process each closed bar timestamp at most once.
    if (!bar.time.empty() && last_bar_time_.has_value() && bar.time == *last_bar_time_) {
        return;
    }
    if (!bar.time.empty()) {
        last_bar_time_ = bar.time;
    }

    // 1. Capture strictly pre-prediction variance BEFORE incorporating bar t's return.
    const std::optional<double> prior_var =
        volatility_.has_variance() ? std::optional<double>{volatility_.bar_variance()} : std::nullopt;
    const std::optional<double> spread_rel =
        allow_trading ? quote_spread_rel(ctx) : std::nullopt;

    // 2. Update single two-state Kalman filter (and optional multi-speed ensemble) on log(price).
    const double log_p = std::log(price);
    models::KalmanEstimate est{};
    bool shock_flag = false;
    double trend_score = 0.0;
    bool kalman_ready = false;

    if (config_.use_ensemble) {
        const auto ens_res = ensemble_.update(log_p, prior_var, spread_rel);
        if (!ens_res) {
            spdlog::warn("[{}] Kalman ensemble update rejected: {}", config_.instance_id, ens_res.error());
            return;
        }
        est = ens_res->slow;
        est.velocity = ens_res->velocity;
        est.velocity_variance = ens_res->velocity_variance;
        est.velocity_std = std::sqrt(std::max(ens_res->velocity_variance, 1e-16));
        est.trend_score = ens_res->trend_score;
        est.norm_innovation_ewma = ens_res->norm_innovation_ewma;
        est.nis_ewma = ens_res->nis_ewma_max;
        est.shock_detected = ens_res->shock_detected;
        est.ready = ens_res->ready;
        trend_score = ens_res->trend_score;
        shock_flag = ens_res->shock_detected;
        kalman_ready = ens_res->ready;
    } else {
        const auto estimate_res = model_.update(log_p, prior_var, spread_rel);
        if (!estimate_res) {
            spdlog::warn("[{}] Kalman update rejected: {}", config_.instance_id, estimate_res.error());
            return;
        }
        est = *estimate_res;
        trend_score = est.trend_score;
        shock_flag = est.shock_detected;
        kalman_ready = est.ready;
    }

    if (shock_flag) {
        shock_cooldown_remaining_ = config_.shock_cooldown_bars;
    } else if (shock_cooldown_remaining_ > 0) {
        --shock_cooldown_remaining_;
    }
    const bool effective_shock = shock_flag || (shock_cooldown_remaining_ > 0);

    // 3. Update EWMA volatility strictly AFTER Kalman prediction/update.
    (void)volatility_.update(price);
    (void)fast_volatility_.update(price);

    // 4. Maintain SMA window for optional SMA+allocator ablation mode.
    sma_closes_.push_back(price);
    while (sma_closes_.size() > config_.sma_slow_period) {
        sma_closes_.pop_front();
    }

    const bool signal_ready = (config_.signal_source == AdaptiveSignalSource::Kalman)
        ? kalman_ready
        : (sma_closes_.size() >= config_.sma_slow_period);

    const double annual_vol = config_.use_dual_volatility
        ? std::max(fast_volatility_.annualized(), volatility_.annualized())
        : volatility_.annualized();
    const double bar_vol = config_.use_dual_volatility
        ? std::max(fast_volatility_.bar_volatility(), volatility_.bar_volatility())
        : volatility_.bar_volatility();

    AdaptiveTrendSnapshot snap{};
    snap.time = bar.time;
    snap.close = price;
    snap.filtered_price = est.filtered_price;
    snap.velocity = est.velocity;
    snap.velocity_std = est.velocity_std;
    snap.trend_score = est.trend_score;
    snap.innovation = est.innovation;
    snap.innovation_variance = est.innovation_variance;
    snap.normalized_innovation = est.normalized_innovation;
    snap.norm_innovation_ewma = est.norm_innovation_ewma;
    snap.nis_ewma = est.nis_ewma;
    snap.process_noise_level = est.process_noise_level;
    snap.process_noise_velocity = est.process_noise_velocity;
    snap.measurement_noise = est.measurement_noise;
    snap.bar_volatility = bar_vol;
    snap.annual_volatility = annual_vol;
    snap.shock_detected = est.shock_detected;
    snap.is_warmup = !allow_trading;

    const auto acct = allow_trading ? ctx.account_summary() : std::nullopt;
    const bool portfolio_valid =
        acct.has_value() && acct->net_liquidation.has_value() &&
        std::isfinite(*acct->net_liquidation) && *acct->net_liquidation > 0.0;

    if (!allow_trading || !portfolio_valid) {
        if (config_.record_history) {
            history_.push_back(std::move(snap));
        }
        return;
    }

    const double equity = *acct->net_liquidation;
    const auto dd_res = drawdown_.update(equity);
    if (!dd_res) {
        spdlog::warn("[{}] Drawdown update rejected: {}", config_.instance_id, dd_res.error());
        return;
    }
    const auto& dd = *dd_res;
    snap.equity = equity;
    snap.drawdown = dd.drawdown;
    snap.effective_drawdown = dd.effective_drawdown;
    snap.drawdown_multiplier = dd.risk_multiplier;
    snap.halted = dd.halted;

    const std::size_t bar_idx = trading_bar_index_++;
    const bool schedule_allows_trade = (bar_idx % config_.rebalance_every_bars == 0);

    const double current_shares = ctx.net_position(config_.contract);
    snap.current_shares = current_shares;
    snap.current_weight = (current_shares * price) / equity;
    snap.target_shares = current_shares;
    snap.desired_weight = snap.current_weight;

    if (!signal_ready || !volatility_.ready() || !ctx.is_trading_ready()) {
        if (config_.record_history) {
            history_.push_back(std::move(snap));
        }
        return;
    }

    portfolio::AllocationDecision alloc{};
    if (config_.signal_source == AdaptiveSignalSource::Kalman) {
        alloc = allocator_.evaluate_score(
            trend_score,
            annual_vol,
            dd.effective_drawdown,
            dd.risk_multiplier);
    } else {
        const double sma_sig = compute_sma_signal().value_or(0.0);
        alloc = allocator_.evaluate_signal(
            sma_sig,
            annual_vol,
            dd.effective_drawdown,
            dd.risk_multiplier);
        alloc.trend_score = sma_sig;
    }

    // Optional fixed-share ablation mode (overrides equity-proportional weight when vol/dd are off).
    double target_weight = alloc.target_weight;
    if (config_.fixed_position_qty.has_value()) {
        const double lower = config_.allocation.allow_short ? -1.0 : 0.0;
        const double sig_clamped = std::clamp(alloc.signal, lower, 1.0);
        const double fixed_shares = std::trunc(sig_clamped * *config_.fixed_position_qty);
        target_weight = (fixed_shares * price) / equity;
    }

    const bool force_emergency = dd.halted && std::abs(current_shares) > 1e-12;
    const auto plan = rebalancer_.plan(
        equity,
        price,
        current_shares,
        target_weight,
        effective_shock,
        schedule_allows_trade,
        force_emergency);

    snap.signal = alloc.signal;
    snap.vol_scale = alloc.vol_scale;
    snap.target_weight = target_weight;
    snap.desired_weight = plan.desired_weight;
    snap.target_shares = plan.target_shares;
    snap.delta_shares = plan.delta_shares;
    snap.blocked_by_shock = plan.blocked_by_shock;
    snap.blocked_by_band = plan.blocked_by_band;
    snap.blocked_by_schedule = plan.blocked_by_schedule;
    snap.is_emergency_reduction = plan.is_emergency_reduction;

    if (plan.should_trade && std::abs(plan.delta_shares) > 1e-12) {
        if (ctx.has_working_orders(
                config_.contract,
                /*only_this_strategy=*/true,
                /*include_exit_legs=*/false)) {
            if (auto cancelled = ctx.cancel_strategy_orders(); !cancelled) {
                spdlog::warn(
                    "[{}] failed to cancel stale working orders: {}",
                    config_.instance_id,
                    cancelled.error());
                if (config_.record_history) {
                    history_.push_back(std::move(snap));
                }
                return;
            }
        }

        const Side side = plan.delta_shares > 0.0 ? Side::Buy : Side::Sell;
        const double qty = std::abs(plan.delta_shares);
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
            spdlog::warn("[{}] AdaptiveTrend rebalance order rejected: {}", config_.instance_id, res.error());
        } else {
            snap.traded = true;
        }
    }

    if (config_.record_history) {
        history_.push_back(std::move(snap));
    }
}

} // namespace strategy
