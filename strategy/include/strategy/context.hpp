#pragma once

#include "strategy/types.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace strategy {

class StrategyContext {
public:
    StrategyContext() = default;
    virtual ~StrategyContext() = default;

    StrategyContext(const StrategyContext&) = delete;
    StrategyContext& operator=(const StrategyContext&) = delete;

    // --- Runtime & Session Status ---
    [[nodiscard]] virtual std::string_view strategy_id() const noexcept = 0;
    [[nodiscard]] virtual std::int64_t now_ms() const noexcept = 0;
    [[nodiscard]] virtual bool is_connected() const noexcept = 0;
    [[nodiscard]] virtual bool is_trading_ready() const noexcept = 0;
    [[nodiscard]] virtual std::string_view default_account() const noexcept = 0;
    [[nodiscard]] virtual const RiskStatus& risk_status() const noexcept = 0;
    [[nodiscard]] virtual const PacingStats& pacing_stats() const noexcept = 0;

    // --- Resolved Contract Metadata ---
    [[nodiscard]] virtual std::optional<ResolvedContract> resolved_contract(std::string_view symbol) const = 0;
    [[nodiscard]] virtual std::optional<ResolvedContract> resolved_contract(std::int64_t con_id) const = 0;
    [[nodiscard]] virtual double round_to_min_tick(double price, const ContractSpec& contract) const = 0;

    // --- Live Market Data Cache ---
    [[nodiscard]] virtual std::optional<QuoteSnapshot> latest_quote(std::string_view symbol) const = 0;
    [[nodiscard]] virtual std::optional<QuoteSnapshot> latest_quote(std::int64_t con_id) const = 0;
    [[nodiscard]] virtual std::span<const BarData> closed_bars(std::string_view symbol) const = 0;
    [[nodiscard]] virtual std::span<const BarData> closed_bars(int req_id) const = 0;
    [[nodiscard]] virtual std::optional<BarData> forming_bar(std::string_view symbol) const = 0;

    // --- Portfolio, Account, PnL & Working Order State ---
    [[nodiscard]] virtual std::vector<Position> positions() const = 0;
    [[nodiscard]] virtual std::optional<Position> position(const ContractSpec& contract) const = 0;
    [[nodiscard]] virtual double net_position(const ContractSpec& contract) const = 0;
    [[nodiscard]] virtual double net_position(std::string_view symbol) const = 0;

    [[nodiscard]] virtual std::optional<AccountSummary> account_summary(
        std::string_view account = "") const = 0;
    [[nodiscard]] virtual std::optional<AccountPnL> account_pnl(
        std::string_view account = "") const = 0;
    [[nodiscard]] virtual std::optional<PositionPnL> position_pnl(std::int64_t con_id) const = 0;

    [[nodiscard]] virtual std::vector<OrderRecord> working_orders(
        bool only_this_strategy = true,
        bool include_exit_legs = true) const = 0;
    [[nodiscard]] virtual bool has_working_orders(
        const ContractSpec& contract,
        bool only_this_strategy = true,
        bool include_exit_legs = true) const = 0;
    [[nodiscard]] virtual std::optional<OrderRecord> order(long order_id) const = 0;
    [[nodiscard]] virtual std::optional<OrderRecord> order_by_client_id(
        std::string_view client_order_id) const = 0;

    // --- Order & Stream Execution ---
    [[nodiscard]] virtual std::string next_client_order_id(std::string_view tag = "") = 0;
    [[nodiscard]] virtual Result<PlaceOrderResult> submit_order(OrderRequest request) = 0;
    [[nodiscard]] virtual Result<CancelOrderResult> cancel_order(long order_id) = 0;
    [[nodiscard]] virtual Result<std::size_t> cancel_strategy_orders() = 0;
    [[nodiscard]] virtual Result<void> global_cancel() = 0;

    [[nodiscard]] virtual Result<QuoteSnapshot> request_quote_snapshot(
        const ContractSpec& contract,
        bool regulatory_snapshot = false) = 0;
    [[nodiscard]] virtual Result<BarsResponse> request_historical_bars(
        const BarsRequest& request) = 0;

    [[nodiscard]] virtual Result<QuoteStreamHandle> start_quote_stream(const QuoteSubscription& sub) = 0;
    [[nodiscard]] virtual Result<int> start_bar_stream(const BarSubscription& sub) = 0;
    [[nodiscard]] virtual Result<void> stop_quote_stream(int req_id) = 0;
    [[nodiscard]] virtual Result<void> stop_bar_stream(int req_id) = 0;

    virtual void request_stop(std::string reason = "") = 0;
};

} // namespace strategy
