#include "strategy/strategies/kalman_indicator.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <utility>

namespace strategy {

namespace {

std::vector<std::unique_ptr<Indicator>> ensure_non_empty_indicators(
    std::vector<std::unique_ptr<Indicator>> indicators) {
    std::erase_if(indicators, [](const auto& ptr) { return ptr == nullptr; });
    if (indicators.empty()) {
        return create_default_indicators();
    }
    return indicators;
}

} // namespace

KalmanIndicatorStrategy::KalmanIndicatorStrategy(
    KalmanStrategyConfig config,
    std::vector<std::unique_ptr<Indicator>> indicators)
    : config_(std::move(config)),
      indicators_(ensure_non_empty_indicators(std::move(indicators))),
      filter_(
          indicators_.size() + (config_.include_intercept ? 1U : 0U),
          config_.kalman,
          config_.include_intercept) {}

Result<KalmanStrategyConfig> KalmanIndicatorStrategy::parse_config(const nlohmann::json& j) {
    if (!j.is_object()) {
        return std::unexpected("KalmanIndicatorStrategy config must be a JSON object");
    }

    KalmanStrategyConfig cfg{};
    cfg.instance_id = j.value("id", cfg.instance_id);
    if (cfg.instance_id.empty()) {
        return std::unexpected("KalmanIndicatorStrategy 'id' must not be empty");
    }

    if (j.contains("contract") && j.at("contract").is_object()) {
        cfg.contract = j.at("contract").get<ContractSpec>();
    } else if (j.contains("symbol")) {
        cfg.contract = ContractSpec::stock(
            j.at("symbol").get<std::string>(),
            j.value("exchange", std::string("SMART")),
            j.value("currency", std::string("USD")));
    }
    if (cfg.contract.con_id <= 0 && cfg.contract.symbol.empty()) {
        return std::unexpected("KalmanIndicatorStrategy requires contract symbol or con_id");
    }

    cfg.bar_size = j.value("bar_size", cfg.bar_size);
    cfg.warmup_duration = j.value("warmup_duration", cfg.warmup_duration);
    cfg.use_rth = j.value("use_rth", cfg.use_rth);
    cfg.include_intercept = j.value("include_intercept", cfg.include_intercept);

    cfg.kalman.initial_variance = j.value("initial_variance", cfg.kalman.initial_variance);
    cfg.kalman.process_noise = j.value("process_noise", cfg.kalman.process_noise);
    cfg.kalman.measurement_noise = j.value("measurement_noise", cfg.kalman.measurement_noise);
    cfg.kalman.min_measurement_noise = j.value("min_measurement_noise", cfg.kalman.min_measurement_noise);
    cfg.kalman.max_measurement_noise = j.value("max_measurement_noise", cfg.kalman.max_measurement_noise);
    cfg.kalman.adaptive_measurement_noise =
        j.value("adaptive_measurement_noise", cfg.kalman.adaptive_measurement_noise);
    cfg.kalman.measurement_ewma_alpha =
        j.value("measurement_ewma_alpha", cfg.kalman.measurement_ewma_alpha);
    cfg.kalman.weight_decay = j.value("weight_decay", cfg.kalman.weight_decay);
    cfg.kalman.non_negative_weights =
        j.value("non_negative_weights", cfg.kalman.non_negative_weights);
    if (j.contains("max_abs_weight")) {
        if (j.at("max_abs_weight").is_null()) {
            cfg.kalman.max_abs_weight.reset();
        } else {
            cfg.kalman.max_abs_weight = j.at("max_abs_weight").get<double>();
        }
    }

    cfg.min_kalman_updates = j.value("min_kalman_updates", cfg.min_kalman_updates);
    cfg.entry_z = j.value("entry_z", cfg.entry_z);
    cfg.exit_z = j.value("exit_z", cfg.exit_z);
    cfg.full_size_z = j.value("full_size_z", cfg.full_size_z);
    cfg.max_position_qty = j.value("max_position_qty", cfg.max_position_qty);
    cfg.min_rebalance_qty = j.value("min_rebalance_qty", cfg.min_rebalance_qty);
    cfg.allow_short = j.value("allow_short", cfg.allow_short);
    cfg.limit_slippage_bps = j.value("limit_slippage_bps", cfg.limit_slippage_bps);
    cfg.record_history = j.value("record_history", cfg.record_history);

    if (j.contains("order_type")) {
        auto parsed_ot = parse_order_type(j.at("order_type").get<std::string>());
        if (!parsed_ot) return std::unexpected(parsed_ot.error());
        cfg.order_type = *parsed_ot;
    }

    if (!std::isfinite(cfg.kalman.initial_variance) || cfg.kalman.initial_variance <= 0.0 ||
        !std::isfinite(cfg.kalman.process_noise) || cfg.kalman.process_noise < 0.0 ||
        !std::isfinite(cfg.kalman.measurement_noise) || cfg.kalman.measurement_noise <= 0.0 ||
        !std::isfinite(cfg.kalman.min_measurement_noise) || cfg.kalman.min_measurement_noise <= 0.0 ||
        !std::isfinite(cfg.kalman.max_measurement_noise) ||
        cfg.kalman.max_measurement_noise < cfg.kalman.min_measurement_noise) {
        return std::unexpected("Kalman variances must be finite and positive (process_noise >= 0, min <= max)");
    }
    if (cfg.kalman.weight_decay <= 0.0 || cfg.kalman.weight_decay > 1.0) {
        return std::unexpected("weight_decay must be in (0, 1]");
    }
    if (cfg.exit_z < 0.0 || cfg.entry_z <= 0.0 || cfg.exit_z > cfg.entry_z ||
        cfg.full_size_z < cfg.entry_z) {
        return std::unexpected("requires 0 <= exit_z <= entry_z <= full_size_z and entry_z > 0");
    }
    if (!std::isfinite(cfg.max_position_qty) || cfg.max_position_qty <= 0.0) {
        return std::unexpected("max_position_qty must be > 0");
    }
    if (!std::isfinite(cfg.min_rebalance_qty) || cfg.min_rebalance_qty <= 0.0) {
        return std::unexpected("min_rebalance_qty must be > 0");
    }

    return cfg;
}

Result<std::unique_ptr<Strategy>> KalmanIndicatorStrategy::from_json_config(const nlohmann::json& j) {
    auto cfg = parse_config(j);
    if (!cfg) return std::unexpected(cfg.error());

    std::vector<std::unique_ptr<Indicator>> indicators;
    if (j.contains("indicators")) {
        if (!j.at("indicators").is_array() || j.at("indicators").empty()) {
            return std::unexpected("'indicators' must be a non-empty array");
        }
        for (const auto& item : j.at("indicators")) {
            auto ind = create_indicator(item);
            if (!ind) return std::unexpected(ind.error());
            indicators.push_back(std::move(*ind));
        }
    } else {
        indicators = create_default_indicators();
    }

    return std::make_unique<KalmanIndicatorStrategy>(std::move(*cfg), std::move(indicators));
}

SubscriptionPlan KalmanIndicatorStrategy::subscriptions() const {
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

std::vector<std::string> KalmanIndicatorStrategy::feature_names() const {
    std::vector<std::string> names;
    names.reserve(filter_.dimension());
    if (config_.include_intercept) {
        names.emplace_back("intercept");
    }
    for (const auto& ind : indicators_) {
        names.emplace_back(ind->name());
    }
    return names;
}

double KalmanIndicatorStrategy::compute_target_position(
    double current_position,
    double z_score) const noexcept {
    if (!std::isfinite(z_score)) return current_position;

    const double abs_z = std::abs(z_score);
    if (abs_z < config_.exit_z) {
        return 0.0;
    }

    // If signal flipped against our existing position past exit_z, flatten at minimum.
    const bool opposing_existing =
        (current_position > 0.0 && z_score < -config_.exit_z) ||
        (current_position < 0.0 && z_score > config_.exit_z);

    if (abs_z < config_.entry_z) {
        return opposing_existing ? 0.0 : current_position;
    }

    double unit_scale = std::clamp(z_score / config_.full_size_z, -1.0, 1.0);
    if (!config_.allow_short && unit_scale < 0.0) {
        unit_scale = 0.0;
    }
    return std::round(unit_scale * config_.max_position_qty);
}

void KalmanIndicatorStrategy::on_warmup_bars(
    StrategyContext& ctx,
    const ContractSpec&,
    std::span<const BarData> bars) {
    for (auto& ind : indicators_) {
        ind->reset();
    }
    filter_.reset();
    prev_close_.reset();
    prev_features_.reset();
    history_.clear();

    for (const auto& bar : bars) {
        step_bar(ctx, bar, /*allow_trading=*/false);
    }
}

void KalmanIndicatorStrategy::on_bar(StrategyContext& ctx, const BarEvent& event) {
    if (!event.closed) return;
    step_bar(ctx, event.bar, /*allow_trading=*/true);
}

void KalmanIndicatorStrategy::step_bar(
    StrategyContext& ctx,
    const BarData& bar,
    bool allow_trading) {
    if (!std::isfinite(bar.close) || bar.close <= 0.0) return;

    double realized_return = 0.0;
    if (prev_close_.has_value() && *prev_close_ > 0.0) {
        realized_return = std::log(bar.close / *prev_close_);
        if (prev_features_.has_value()) {
            (void)filter_.update(*prev_features_, realized_return);
        }
    }
    prev_close_ = bar.close;

    // Update all polymorphic indicators on bar close t.
    std::vector<double> raw_indicators;
    raw_indicators.reserve(indicators_.size());
    bool all_ready = true;
    for (auto& ind : indicators_) {
        const auto val = ind->update(bar);
        if (!val.has_value() || !std::isfinite(*val)) {
            all_ready = false;
            raw_indicators.push_back(0.0);
        } else {
            raw_indicators.push_back(*val);
        }
    }

    if (!all_ready) {
        prev_features_.reset();
        return;
    }

    std::vector<double> features;
    features.reserve(filter_.dimension());
    if (config_.include_intercept) {
        features.push_back(1.0);
    }
    features.insert(features.end(), raw_indicators.begin(), raw_indicators.end());

    const auto pred = filter_.predict(features);
    prev_features_ = std::move(features);
    if (!pred) return;

    const double current_pos = ctx.net_position(config_.contract);
    const bool filter_warmed = filter_.update_count() >= config_.min_kalman_updates;
    const double target_pos = filter_warmed
        ? compute_target_position(current_pos, pred->z_score)
        : 0.0;

    if (config_.record_history) {
        history_.push_back(KalmanStepSnapshot{
            .time = bar.time,
            .close = bar.close,
            .realized_return = realized_return,
            .predicted_return = pred->mean,
            .predicted_std = pred->std_dev,
            .z_score = pred->z_score,
            .measurement_noise = filter_.measurement_noise(),
            .target_position = target_pos,
            .is_warmup = !allow_trading,
            .indicator_values = std::move(raw_indicators),
            .weights = filter_.weights(),
            .weight_stds = filter_.weight_stds(),
        });
    }

    if (!allow_trading || !filter_warmed || !ctx.is_trading_ready()) {
        return;
    }

    const double delta = target_pos - current_pos;
    // Always allow full exits to 0 even if |current_pos| < min_rebalance_qty; otherwise enforce min_rebalance_qty.
    const bool is_full_flatten = (std::abs(target_pos) <= 1e-9 && std::abs(current_pos) > 1e-9);
    if (!is_full_flatten && std::abs(delta) < config_.min_rebalance_qty) {
        return;
    }

    if (ctx.has_working_orders(config_.contract, /*only_this_strategy=*/true)) {
        if (auto cancelled = ctx.cancel_strategy_orders(); !cancelled) {
            spdlog::warn("[{}] failed to cancel stale working orders: {}", config_.instance_id, cancelled.error());
            return;
        }
    }

    const Side side = delta > 0.0 ? Side::Buy : Side::Sell;
    const double qty = std::abs(delta);
    OrderBuilder builder(side, config_.contract, qty);
    builder.tif(TimeInForce::Day);

    if (config_.order_type == OrderType::Market) {
        builder.market();
    } else {
        const double slip = config_.limit_slippage_bps / 10000.0;
        const double raw_px = (side == Side::Buy)
            ? bar.close * (1.0 + slip)
            : bar.close * (1.0 - slip);
        builder.limit(ctx.round_to_min_tick(raw_px, config_.contract));
    }

    if (auto res = ctx.submit_order(builder.build()); !res) {
        spdlog::warn("[{}] Kalman rebalance order rejected: {}", config_.instance_id, res.error());
    }
}

} // namespace strategy
