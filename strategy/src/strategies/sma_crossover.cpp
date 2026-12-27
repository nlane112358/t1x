#include "strategy/strategies/sma_crossover.hpp"

#include <spdlog/spdlog.h>

#include <cmath>
#include <numeric>
#include <utility>

namespace strategy {

SmaCrossoverStrategy::SmaCrossoverStrategy(SmaCrossoverConfig config)
    : config_(std::move(config)) {}

Result<SmaCrossoverConfig> SmaCrossoverStrategy::parse_config(const nlohmann::json& j) {
    if (!j.is_object()) {
        return std::unexpected("SmaCrossoverStrategy config must be a JSON object");
    }

    SmaCrossoverConfig cfg{};
    cfg.instance_id = j.value("id", cfg.instance_id);
    if (cfg.instance_id.empty()) {
        return std::unexpected("SmaCrossoverStrategy 'id' must not be empty");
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
        return std::unexpected("SmaCrossoverStrategy requires contract symbol or con_id");
    }

    cfg.bar_size = j.value("bar_size", cfg.bar_size);
    cfg.warmup_duration = j.value("warmup_duration", cfg.warmup_duration);
    cfg.use_rth = j.value("use_rth", cfg.use_rth);
    cfg.fast_period = j.value("fast_period", cfg.fast_period);
    cfg.slow_period = j.value("slow_period", cfg.slow_period);
    cfg.order_quantity = j.value("order_quantity", cfg.order_quantity);
    cfg.allow_short = j.value("allow_short", cfg.allow_short);
    cfg.limit_slippage_bps = j.value("limit_slippage_bps", cfg.limit_slippage_bps);

    if (j.contains("take_profit_pct") && !j.at("take_profit_pct").is_null()) {
        cfg.take_profit_pct = j.at("take_profit_pct").get<double>();
    }
    if (j.contains("stop_loss_pct") && !j.at("stop_loss_pct").is_null()) {
        cfg.stop_loss_pct = j.at("stop_loss_pct").get<double>();
    }

    if (cfg.fast_period < 1 || cfg.slow_period <= cfg.fast_period) {
        return std::unexpected("SmaCrossoverStrategy requires 1 <= fast_period < slow_period");
    }
    if (!std::isfinite(cfg.order_quantity) || cfg.order_quantity <= 0.0) {
        return std::unexpected("SmaCrossoverStrategy requires positive finite order_quantity");
    }
    if (!std::isfinite(cfg.limit_slippage_bps) || cfg.limit_slippage_bps < 0.0) {
        return std::unexpected("SmaCrossoverStrategy requires non-negative limit_slippage_bps");
    }
    if (cfg.take_profit_pct && (!std::isfinite(*cfg.take_profit_pct) || *cfg.take_profit_pct <= 0.0)) {
        return std::unexpected("SmaCrossoverStrategy take_profit_pct must be > 0");
    }
    if (cfg.stop_loss_pct && (!std::isfinite(*cfg.stop_loss_pct) || *cfg.stop_loss_pct <= 0.0 || *cfg.stop_loss_pct >= 1.0)) {
        return std::unexpected("SmaCrossoverStrategy stop_loss_pct must be in (0, 1)");
    }

    return cfg;
}

Result<std::unique_ptr<Strategy>> SmaCrossoverStrategy::from_json_config(const nlohmann::json& j) {
    auto cfg = parse_config(j);
    if (!cfg) return std::unexpected(cfg.error());
    return std::make_unique<SmaCrossoverStrategy>(std::move(*cfg));
}

SubscriptionPlan SmaCrossoverStrategy::subscriptions() const {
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
        .max_history = std::max<std::size_t>(config_.slow_period * 4, 128),
    });
    return plan;
}

void SmaCrossoverStrategy::push_close(double close) {
    if (!std::isfinite(close) || close <= 0.0) return;
    closes_.push_back(close);
    while (closes_.size() > config_.slow_period) {
        closes_.pop_front();
    }
}

double SmaCrossoverStrategy::compute_sma(
    const std::deque<double>& window,
    std::size_t period) noexcept {
    const auto start = window.end() - static_cast<std::ptrdiff_t>(period);
    const double sum = std::accumulate(start, window.end(), 0.0);
    return sum / static_cast<double>(period);
}

std::optional<double> SmaCrossoverStrategy::fast_sma() const noexcept {
    if (closes_.size() < config_.fast_period) return std::nullopt;
    return compute_sma(closes_, config_.fast_period);
}

std::optional<double> SmaCrossoverStrategy::slow_sma() const noexcept {
    if (closes_.size() < config_.slow_period) return std::nullopt;
    return compute_sma(closes_, config_.slow_period);
}

void SmaCrossoverStrategy::on_warmup_bars(
    StrategyContext&,
    const ContractSpec&,
    std::span<const BarData> bars) {
    closes_.clear();
    prev_regime_.reset();
    for (const auto& bar : bars) {
        push_close(bar.close);
        if (closes_.size() >= config_.slow_period) {
            const double fast = compute_sma(closes_, config_.fast_period);
            const double slow = compute_sma(closes_, config_.slow_period);
            if (fast > slow) {
                prev_regime_ = 1;
            } else if (fast < slow) {
                prev_regime_ = -1;
            }
        }
    }
}

void SmaCrossoverStrategy::on_bar(StrategyContext& ctx, const BarEvent& event) {
    if (!event.closed) return;
    push_close(event.bar.close);

    const auto fast = fast_sma();
    const auto slow = slow_sma();
    if (!fast || !slow) return;

    const int regime = (*fast > *slow) ? 1 : ((*fast < *slow) ? -1 : 0);
    if (regime == 0) return;

    const bool crossed = prev_regime_.has_value() && (*prev_regime_ != regime);
    prev_regime_ = regime;
    if (!crossed) return;

    if (!ctx.is_trading_ready()) {
        spdlog::info(
            "[{}] crossover signal (regime={}) skipped: trading not ready",
            config_.instance_id,
            regime);
        return;
    }

    // Do not stack duplicate entry orders while a non-exit entry order is still working.
    if (ctx.has_working_orders(
            config_.contract,
            /*only_this_strategy=*/true,
            /*include_exit_legs=*/false)) {
        spdlog::info(
            "[{}] crossover signal skipped: entry order still working",
            config_.instance_id);
        return;
    }

    const double current_pos = ctx.net_position(config_.contract);
    const double target_pos = (regime > 0)
        ? config_.order_quantity
        : (config_.allow_short ? -config_.order_quantity : 0.0);
    const double delta = target_pos - current_pos;
    if (std::abs(delta) <= 1e-9) return;

    // Clear working bracket exit legs on an existing position before reversing/flattening.
    if (current_pos != 0.0 &&
        ctx.has_working_orders(config_.contract, /*only_this_strategy=*/true, /*include_exit_legs=*/true)) {
        if (auto cancelled = ctx.cancel_strategy_orders(); !cancelled) {
            spdlog::warn("[{}] failed to cancel existing exit legs: {}", config_.instance_id, cancelled.error());
            return;
        }
    }

    const Side side = delta > 0.0 ? Side::Buy : Side::Sell;
    const double qty = std::abs(delta);
    const double slip = config_.limit_slippage_bps / 10000.0;
    const double raw_limit = (side == Side::Buy)
        ? event.bar.close * (1.0 + slip)
        : event.bar.close * (1.0 - slip);
    const double entry_limit = ctx.round_to_min_tick(raw_limit, config_.contract);

    auto builder = OrderBuilder(side, config_.contract, qty)
        .limit(entry_limit)
        .tif(TimeInForce::Day);

    // Attach bracket TP/SL only when opening a fresh directional position from flat.
    const bool opening_from_flat = std::abs(current_pos) <= 1e-9;
    if (opening_from_flat) {
        if (config_.take_profit_pct) {
            const double raw_tp = (side == Side::Buy)
                ? entry_limit * (1.0 + *config_.take_profit_pct)
                : entry_limit * (1.0 - *config_.take_profit_pct);
            builder.take_profit(ctx.round_to_min_tick(raw_tp, config_.contract));
        }
        if (config_.stop_loss_pct) {
            const double raw_sl = (side == Side::Buy)
                ? entry_limit * (1.0 - *config_.stop_loss_pct)
                : entry_limit * (1.0 + *config_.stop_loss_pct);
            builder.stop_loss(ctx.round_to_min_tick(raw_sl, config_.contract));
        }
    }

    auto res = ctx.submit_order(builder.build());
    if (!res) {
        spdlog::warn("[{}] order submission rejected: {}", config_.instance_id, res.error());
        return;
    }

    spdlog::info(
        "[{}] submitted {} {} {} @ {} (order_id={} ref={})",
        config_.instance_id,
        to_string(side),
        qty,
        config_.contract.normalized_symbol(),
        entry_limit,
        res->order_id,
        res->client_order_id);
}

} // namespace strategy
