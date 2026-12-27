#pragma once

#include "strategy/client.hpp"
#include "strategy/strategy.hpp"
#include "strategy/types.hpp"

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace strategy {

struct BacktestConfig {
    double initial_cash = 100000.0;
    double slippage_bps = 1.0;            // Adverse slippage on MKT / STP fills
    double commission_per_share = 0.005;  // IBKR fixed US equity commission ($0.005/sh)
    double min_commission_per_order = 1.0;
    double max_commission_pct = 0.01;     // IBKR 1% trade-value cap on minimum commission
    std::size_t warmup_bars = 60;         // Leading bars fed to on_warmup_bars()
    double bars_per_year = 252.0;         // 252 for 1d, 1638 for 1h, 19656 for 5m RTH
    double min_tick = 0.01;
    std::int64_t con_id = 756733;
    std::string account = "BACKTEST";
    bool flatten_on_finish = false;
};

struct EquityPoint {
    std::string time{};
    double close = 0.0;
    double cash = 0.0;
    double position = 0.0;
    double market_value = 0.0;
    double equity = 0.0;
    double realized_pnl = 0.0;
    double unrealized_pnl = 0.0;
    double drawdown_pct = 0.0;
};

struct BacktestMetrics {
    double initial_equity = 0.0;
    double final_equity = 0.0;
    double total_return_pct = 0.0;
    double buy_and_hold_return_pct = 0.0;
    double annualized_return_pct = 0.0;
    double annualized_volatility_pct = 0.0;
    double sharpe_ratio = 0.0;
    double sortino_ratio = 0.0;
    double max_drawdown_pct = 0.0;
    double calmar_ratio = 0.0;
    double total_commissions = 0.0;
    double turnover = 0.0;
    std::size_t total_bars = 0;
    std::size_t warmup_bars = 0;
    std::size_t traded_bars = 0;
    std::size_t total_fills = 0;
};

struct BacktestResult {
    BacktestMetrics metrics{};
    std::vector<EquityPoint> equity_curve{};
    std::vector<ExecutionRecord> executions{};
    std::vector<OrderRecord> orders{};
};

class BacktestBrokerClient final : public BrokerClient {
public:
    BacktestBrokerClient(
        ContractSpec contract,
        std::vector<BarData> warmup_slice,
        BacktestConfig config);

    // Evaluates working orders submitted on prior bars against `bar`'s OHLC path,
    // updates portfolio mark-to-market at `bar.close`, and appends emitted broker events.
    std::vector<BrokerEvent> on_next_bar(const BarData& bar);

    // Force-closes any remaining open position at `bar.close` (used when flatten_on_finish=true).
    std::vector<BrokerEvent> flatten_at_close(const BarData& bar);

    [[nodiscard]] EquityPoint record_equity_point(const BarData& bar);
    [[nodiscard]] const std::vector<ExecutionRecord>& all_executions() const noexcept { return executions_; }
    [[nodiscard]] std::vector<OrderRecord> all_orders() const;
    [[nodiscard]] double total_commissions() const noexcept { return total_commissions_; }
    [[nodiscard]] double total_traded_notional() const noexcept { return total_traded_notional_; }

    // --- BrokerClient interface ---
    [[nodiscard]] Result<HealthSnapshot> health() override;
    [[nodiscard]] Result<std::vector<Position>> positions(bool refresh = false) override;
    [[nodiscard]] Result<RiskSnapshot> risk() override;
    [[nodiscard]] Result<std::string> server_time() override;
    [[nodiscard]] Result<std::map<std::string, AccountSummary>> accounts(bool refresh = false) override;
    [[nodiscard]] Result<PnLSnapshot> pnl(std::string_view account = "", bool refresh = false) override;
    [[nodiscard]] Result<std::vector<ResolvedContract>> resolve_contract(const ContractSpec& contract) override;
    [[nodiscard]] Result<QuoteSnapshot> quote_snapshot(
        const ContractSpec& contract,
        bool regulatory_snapshot = false) override;
    [[nodiscard]] Result<QuoteStreamHandle> subscribe_quote(const QuoteSubscription& sub) override;
    [[nodiscard]] Result<void> unsubscribe_quote(int req_id) override;
    [[nodiscard]] Result<BarsResponse> fetch_bars(const BarsRequest& req) override;
    [[nodiscard]] Result<void> unsubscribe_bars(int req_id) override;
    [[nodiscard]] Result<PlaceOrderResult> place_order(const OrderRequest& req) override;
    [[nodiscard]] Result<CancelOrderResult> cancel_order(long order_id) override;
    [[nodiscard]] Result<void> global_cancel() override;
    [[nodiscard]] Result<std::vector<OrderRecord>> open_orders(bool refresh = true, bool all = false) override;
    [[nodiscard]] Result<std::vector<ExecutionRecord>> executions(
        const ExecutionsFilter& filter = {},
        bool refresh = true) override;
    [[nodiscard]] Result<std::unique_ptr<EventStream>> subscribe_events(
        const std::vector<std::string>& topics = {},
        const std::vector<std::string>& symbols = {}) override;

private:
    double compute_commission(double shares, double fill_price) const noexcept;
    void apply_fill(
        OrderRecord& ord,
        double fill_price,
        const std::string& time,
        std::vector<BrokerEvent>& events);
    [[nodiscard]] double unrealized_pnl_at(double mark_price) const noexcept;
    [[nodiscard]] AccountSummary build_account_summary(double mark_price) const;

    ContractSpec contract_;
    std::vector<BarData> warmup_slice_;
    BacktestConfig config_;

    double cash_ = 0.0;
    double position_qty_ = 0.0;
    double avg_cost_ = 0.0;
    double cumulative_realized_pnl_ = 0.0;
    double total_commissions_ = 0.0;
    double total_traded_notional_ = 0.0;
    double peak_equity_ = 0.0;
    double last_mark_price_ = 0.0;
    std::string current_session_day_{};

    int next_req_id_ = 1;
    long next_order_id_ = 1;
    std::uint64_t next_exec_seq_ = 1;
    std::uint64_t next_event_seq_ = 1;

    std::map<long, OrderRecord> orders_{};
    std::vector<ExecutionRecord> executions_{};
};

// Runs a full zero-lookahead historical backtest on `strategy` over `bars` without taking ownership,
// leaving `strategy` state/diagnostics inspectable after completion.
[[nodiscard]] Result<BacktestResult> run_backtest(
    Strategy& strategy,
    const ContractSpec& contract,
    std::span<const BarData> bars,
    const BacktestConfig& config = {});

[[nodiscard]] Result<BacktestResult> run_backtest(
    std::unique_ptr<Strategy> strategy,
    const ContractSpec& contract,
    std::span<const BarData> bars,
    const BacktestConfig& config = {});

} // namespace strategy
