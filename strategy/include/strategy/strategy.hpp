#pragma once

#include "strategy/context.hpp"
#include "strategy/types.hpp"

#include <span>
#include <string_view>

namespace strategy {

class Strategy {
public:
    Strategy() = default;
    virtual ~Strategy() = default;

    Strategy(const Strategy&) = delete;
    Strategy& operator=(const Strategy&) = delete;
    Strategy(Strategy&&) = default;
    Strategy& operator=(Strategy&&) = default;

    // Unique instance identifier (used for logging and client_order_id scoping).
    [[nodiscard]] virtual std::string_view id() const noexcept = 0;

    // Declarative contracts and market-data streams resolved/subscribed automatically
    // on startup and re-subscribed after IB Gateway reconnects.
    [[nodiscard]] virtual SubscriptionPlan subscriptions() const { return {}; }

    // If false (default), order/execution/commission callbacks are delivered only
    // for orders submitted or owned by this strategy (`<id>:*`). Override to true
    // for account-wide risk/execution monitor strategies.
    [[nodiscard]] virtual bool receive_unowned_orders() const noexcept { return false; }

    // --- Lifecycle Hooks ---
    virtual void on_start(StrategyContext& ctx) { (void)ctx; }
    virtual void on_stop(StrategyContext& ctx) { (void)ctx; }
    virtual void on_connection(StrategyContext& ctx, const ConnectionEvent& event) {
        (void)ctx;
        (void)event;
    }
    virtual void on_timer(StrategyContext& ctx) { (void)ctx; }

    // --- Market Data Hooks ---
    virtual void on_warmup_bars(
        StrategyContext& ctx,
        const ContractSpec& contract,
        std::span<const BarData> bars) {
        (void)ctx;
        (void)contract;
        (void)bars;
    }
    virtual void on_bar(StrategyContext& ctx, const BarEvent& event) {
        (void)ctx;
        (void)event;
    }
    virtual void on_bar_update(StrategyContext& ctx, const BarEvent& event) {
        (void)ctx;
        (void)event;
    }
    virtual void on_tick(StrategyContext& ctx, const TickEvent& event) {
        (void)ctx;
        (void)event;
    }

    // --- Order & Execution Hooks ---
    virtual void on_order_status(StrategyContext& ctx, const OrderRecord& order) {
        (void)ctx;
        (void)order;
    }
    virtual void on_execution(StrategyContext& ctx, const ExecutionRecord& execution) {
        (void)ctx;
        (void)execution;
    }
    virtual void on_commission(StrategyContext& ctx, const CommissionEvent& commission) {
        (void)ctx;
        (void)commission;
    }

    // --- Portfolio, PnL & Risk Hooks ---
    virtual void on_position(StrategyContext& ctx, std::span<const Position> positions) {
        (void)ctx;
        (void)positions;
    }
    virtual void on_account(StrategyContext& ctx, const AccountSummary& account) {
        (void)ctx;
        (void)account;
    }
    virtual void on_account_pnl(StrategyContext& ctx, const AccountPnL& pnl) {
        (void)ctx;
        (void)pnl;
    }
    virtual void on_position_pnl(StrategyContext& ctx, const PositionPnL& pnl) {
        (void)ctx;
        (void)pnl;
    }
    virtual void on_risk(StrategyContext& ctx, const RiskEvent& event) {
        (void)ctx;
        (void)event;
    }
};

} // namespace strategy
