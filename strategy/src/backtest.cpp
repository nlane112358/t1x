#include "strategy/backtest.hpp"
#include "strategy/engine.hpp"

#include <algorithm>
#include <cmath>
#include <numeric>
#include <optional>
#include <utility>

namespace strategy {

namespace {

std::string extract_session_day(std::string_view timestamp) {
    // Handles both "YYYY-MM-DD HH:MM:SS" (10 chars) and IBKR "YYYYMMDD HH:MM:SS" (8 chars).
    const auto space = timestamp.find_first_of(" T");
    const std::string_view prefix = (space == std::string_view::npos)
        ? timestamp
        : timestamp.substr(0, space);
    return std::string(prefix);
}

std::optional<double> try_match_single_order(
    const OrderRecord& ord,
    const BarData& bar,
    double slippage_bps) {
    const bool is_buy = (ord.action == "BUY");
    const double slip = std::max(0.0, slippage_bps) / 10000.0;

    if (ord.order_type == "MKT") {
        const double base = bar.open > 0.0 ? bar.open : bar.close;
        return is_buy ? (base * (1.0 + slip)) : (base * (1.0 - slip));
    }

    if (ord.order_type == "LMT") {
        if (!ord.limit_price.has_value()) return std::nullopt;
        const double lmt = *ord.limit_price;
        if (is_buy) {
            if (bar.low <= lmt) {
                return (bar.open > 0.0 && bar.open < lmt) ? bar.open : lmt;
            }
        } else {
            if (bar.high >= lmt) {
                return (bar.open > 0.0 && bar.open > lmt) ? bar.open : lmt;
            }
        }
        return std::nullopt;
    }

    if (ord.order_type == "STP") {
        if (!ord.stop_price.has_value()) return std::nullopt;
        const double stp = *ord.stop_price;
        if (is_buy && bar.high >= stp) {
            const double trigger = std::max(bar.open > 0.0 ? bar.open : stp, stp);
            return trigger * (1.0 + slip);
        }
        if (!is_buy && bar.low <= stp) {
            const double trigger = std::min(bar.open > 0.0 ? bar.open : stp, stp);
            return trigger * (1.0 - slip);
        }
        return std::nullopt;
    }

    if (ord.order_type == "STP LMT") {
        if (!ord.stop_price.has_value() || !ord.limit_price.has_value()) return std::nullopt;
        const double stp = *ord.stop_price;
        const double lmt = *ord.limit_price;
        if (is_buy && bar.high >= stp && bar.low <= lmt) {
            return std::min(std::max(bar.open > 0.0 ? bar.open : stp, stp), lmt);
        }
        if (!is_buy && bar.low <= stp && bar.high >= lmt) {
            return std::max(std::min(bar.open > 0.0 ? bar.open : stp, stp), lmt);
        }
        return std::nullopt;
    }

    return std::nullopt;
}

class BorrowedStrategyProxy final : public Strategy {
public:
    explicit BorrowedStrategyProxy(Strategy& target) : target_(target) {}

    std::string_view id() const noexcept override { return target_.id(); }
    SubscriptionPlan subscriptions() const override { return target_.subscriptions(); }
    bool receive_unowned_orders() const noexcept override { return target_.receive_unowned_orders(); }

    void on_start(StrategyContext& ctx) override { target_.on_start(ctx); }
    void on_stop(StrategyContext& ctx) override { target_.on_stop(ctx); }
    void on_connection(StrategyContext& ctx, const ConnectionEvent& event) override {
        target_.on_connection(ctx, event);
    }
    void on_timer(StrategyContext& ctx) override { target_.on_timer(ctx); }

    void on_warmup_bars(
        StrategyContext& ctx,
        const ContractSpec& contract,
        std::span<const BarData> bars) override {
        target_.on_warmup_bars(ctx, contract, bars);
    }
    void on_bar(StrategyContext& ctx, const BarEvent& event) override { target_.on_bar(ctx, event); }
    void on_bar_update(StrategyContext& ctx, const BarEvent& event) override {
        target_.on_bar_update(ctx, event);
    }
    void on_tick(StrategyContext& ctx, const TickEvent& event) override { target_.on_tick(ctx, event); }

    void on_order_status(StrategyContext& ctx, const OrderRecord& order) override {
        target_.on_order_status(ctx, order);
    }
    void on_execution(StrategyContext& ctx, const ExecutionRecord& execution) override {
        target_.on_execution(ctx, execution);
    }
    void on_commission(StrategyContext& ctx, const CommissionEvent& commission) override {
        target_.on_commission(ctx, commission);
    }

    void on_position(StrategyContext& ctx, std::span<const Position> positions) override {
        target_.on_position(ctx, positions);
    }
    void on_account(StrategyContext& ctx, const AccountSummary& account) override {
        target_.on_account(ctx, account);
    }
    void on_account_pnl(StrategyContext& ctx, const AccountPnL& pnl) override {
        target_.on_account_pnl(ctx, pnl);
    }
    void on_position_pnl(StrategyContext& ctx, const PositionPnL& pnl) override {
        target_.on_position_pnl(ctx, pnl);
    }
    void on_risk(StrategyContext& ctx, const RiskEvent& event) override { target_.on_risk(ctx, event); }

private:
    Strategy& target_;
};

} // namespace

BacktestBrokerClient::BacktestBrokerClient(
    ContractSpec contract,
    std::vector<BarData> warmup_slice,
    BacktestConfig config)
    : contract_(std::move(contract)),
      warmup_slice_(std::move(warmup_slice)),
      config_(std::move(config)),
      cash_(config_.initial_cash),
      peak_equity_(config_.initial_cash) {
    if (contract_.con_id <= 0) {
        contract_.con_id = config_.con_id;
    }
    if (!warmup_slice_.empty()) {
        last_mark_price_ = warmup_slice_.back().close;
        current_session_day_ = extract_session_day(warmup_slice_.back().time);
    }
}

double BacktestBrokerClient::compute_commission(double shares, double fill_price) const noexcept {
    const double abs_shares = std::abs(shares);
    if (abs_shares <= 0.0) return 0.0;
    if (config_.commission_per_share <= 0.0 && config_.min_commission_per_order <= 0.0) {
        return 0.0;
    }
    const double raw = std::max(
        abs_shares * std::max(0.0, config_.commission_per_share),
        std::max(0.0, config_.min_commission_per_order));
    const double notional = abs_shares * fill_price;
    if (config_.max_commission_pct > 0.0 && notional > 0.0) {
        return std::min(raw, notional * config_.max_commission_pct);
    }
    return raw;
}

double BacktestBrokerClient::unrealized_pnl_at(double mark_price) const noexcept {
    if (std::abs(position_qty_) <= 1e-9 || mark_price <= 0.0) return 0.0;
    if (position_qty_ > 0.0) {
        return position_qty_ * (mark_price - avg_cost_);
    }
    return std::abs(position_qty_) * (avg_cost_ - mark_price);
}

AccountSummary BacktestBrokerClient::build_account_summary(double mark_price) const {
    const double pos_val = position_qty_ * mark_price;
    const double equity = cash_ + pos_val;
    AccountSummary summary{};
    summary.account = config_.account;
    summary.base_currency = contract_.currency.empty() ? "USD" : contract_.currency;
    summary.net_liquidation = equity;
    summary.total_cash_value = cash_;
    summary.available_funds = equity;
    summary.buying_power = equity * 2.0;
    summary.gross_position_value = std::abs(pos_val);
    summary.cash_by_currency[summary.base_currency] = cash_;
    return summary;
}

void BacktestBrokerClient::apply_fill(
    OrderRecord& ord,
    double fill_price,
    const std::string& time,
    std::vector<BrokerEvent>& events) {
    const double qty = ord.working_quantity();
    if (qty <= 0.0) return;

    const bool is_buy = (ord.action == "BUY");
    const double signed_qty = is_buy ? qty : -qty;
    const double commission = compute_commission(qty, fill_price);

    cash_ -= signed_qty * fill_price + commission;
    total_commissions_ += commission;
    total_traded_notional_ += qty * fill_price;

    double realized_delta = -commission;
    const double q_old = position_qty_;

    if (std::abs(q_old) <= 1e-9 || (q_old * signed_qty > 0.0)) {
        const double total_abs = std::abs(q_old) + qty;
        avg_cost_ = (std::abs(q_old) * avg_cost_ + qty * fill_price) / total_abs;
        position_qty_ = q_old + signed_qty;
    } else if (qty <= std::abs(q_old) + 1e-9) {
        const double gross_pnl = (q_old > 0.0)
            ? qty * (fill_price - avg_cost_)
            : qty * (avg_cost_ - fill_price);
        realized_delta = gross_pnl - commission;
        position_qty_ = q_old + signed_qty;
        if (std::abs(position_qty_) <= 1e-9) {
            position_qty_ = 0.0;
            avg_cost_ = 0.0;
        }
    } else {
        const double closed_qty = std::abs(q_old);
        const double gross_pnl = (q_old > 0.0)
            ? closed_qty * (fill_price - avg_cost_)
            : closed_qty * (avg_cost_ - fill_price);
        realized_delta = gross_pnl - commission;
        position_qty_ = q_old + signed_qty;
        avg_cost_ = fill_price;
    }

    cumulative_realized_pnl_ += realized_delta;

    ord.status = "Filled";
    ord.filled = ord.total_quantity;
    ord.remaining = 0.0;
    ord.avg_fill_price = fill_price;
    ord.last_fill_price = fill_price;

    ExecutionRecord exec{};
    exec.exec_id = "bt-exec-" + std::to_string(next_exec_seq_++);
    exec.order_id = ord.order_id;
    exec.client_order_id = ord.client_order_id;
    exec.account = config_.account;
    exec.contract = ord.contract;
    exec.side = is_buy ? "BOT" : "SLD";
    exec.shares = qty;
    exec.price = fill_price;
    exec.cum_qty = qty;
    exec.avg_price = fill_price;
    exec.exchange = ord.contract.exchange;
    exec.time = time;
    exec.commission = commission;
    exec.commission_currency = ord.contract.currency;
    exec.realized_pnl = realized_delta;
    executions_.push_back(exec);

    events.emplace_back(OrderStatusEvent{
        .header = EventHeader{.seq = next_event_seq_++, .ts_ms = 0},
        .order = ord,
    });
    events.emplace_back(ExecutionEvent{
        .header = EventHeader{.seq = next_event_seq_++, .ts_ms = 0},
        .execution = exec,
    });
    events.emplace_back(CommissionEvent{
        .header = EventHeader{.seq = next_event_seq_++, .ts_ms = 0},
        .exec_id = exec.exec_id,
        .currency = ord.contract.currency,
        .commission_and_fees = commission,
        .realized_pnl = realized_delta,
        .execution = exec,
    });
}

std::vector<BrokerEvent> BacktestBrokerClient::on_next_bar(const BarData& bar) {
    std::vector<BrokerEvent> events;
    const std::string bar_day = extract_session_day(bar.time);
    const bool day_rolled =
        !current_session_day_.empty() && !bar_day.empty() && (bar_day != current_session_day_);

    // 1. Evaluate active non-exit (entry / standalone) orders submitted on prior bars.
    std::vector<long> order_ids;
    order_ids.reserve(orders_.size());
    for (const auto& [id, ord] : orders_) {
        if (!ord.is_terminal() && !ord.is_bracket_exit_leg && ord.status == "Submitted") {
            order_ids.push_back(id);
        }
    }

    bool portfolio_changed = false;
    for (const long oid : order_ids) {
        auto& ord = orders_.at(oid);
        if (ord.is_terminal()) continue;
        if (const auto fill_px = try_match_single_order(ord, bar, config_.slippage_bps)) {
            apply_fill(ord, *fill_px, bar.time, events);
            portfolio_changed = true;

            // Activate any bracket child legs attached to this parent.
            for (auto& [_, child] : orders_) {
                if (child.parent_id == oid && !child.is_terminal() && child.status == "PreSubmitted") {
                    child.status = "Submitted";
                    events.emplace_back(OrderStatusEvent{
                        .header = EventHeader{.seq = next_event_seq_++, .ts_ms = 0},
                        .order = child,
                    });
                }
            }
        }
    }

    // 2. Evaluate active bracket exit legs (evaluating stop-loss legs before take-profit legs).
    std::vector<long> exit_ids;
    for (const auto& [id, ord] : orders_) {
        if (!ord.is_terminal() && ord.is_bracket_exit_leg && ord.status == "Submitted") {
            exit_ids.push_back(id);
        }
    }
    std::sort(exit_ids.begin(), exit_ids.end(), [&](long lhs, long rhs) {
        const auto& a = orders_.at(lhs);
        const auto& b = orders_.at(rhs);
        const bool a_stop = (a.order_type == "STP" || a.order_type == "STP LMT");
        const bool b_stop = (b.order_type == "STP" || b.order_type == "STP LMT");
        if (a_stop != b_stop) return a_stop > b_stop;
        return lhs < rhs;
    });

    for (const long cid : exit_ids) {
        auto& child = orders_.at(cid);
        if (child.is_terminal()) continue;
        if (const auto fill_px = try_match_single_order(child, bar, config_.slippage_bps)) {
            const long parent_id = child.parent_id;
            apply_fill(child, *fill_px, bar.time, events);
            portfolio_changed = true;

            // Cancel OCA sibling legs sharing the same parent_id.
            if (parent_id > 0) {
                for (auto& [_, sibling] : orders_) {
                    if (sibling.order_id != cid &&
                        sibling.parent_id == parent_id &&
                        !sibling.is_terminal()) {
                        sibling.status = "Cancelled";
                        sibling.remaining = 0.0;
                        events.emplace_back(OrderStatusEvent{
                            .header = EventHeader{.seq = next_event_seq_++, .ts_ms = 0},
                            .order = sibling,
                        });
                    }
                }
            }
        }
    }

    // 3. Expire unfilled DAY orders if this is a daily bar or at day rollover for older intraday orders.
    const bool is_daily_cadence = (config_.bars_per_year <= 400.0);
    if (is_daily_cadence || day_rolled) {
        for (auto& [_, ord] : orders_) {
            if (!ord.is_terminal() && ord.tif == "DAY" && ord.status == "Submitted") {
                ord.status = "Cancelled";
                ord.remaining = 0.0;
                events.emplace_back(OrderStatusEvent{
                    .header = EventHeader{.seq = next_event_seq_++, .ts_ms = 0},
                    .order = ord,
                });
            }
        }
    }
    current_session_day_ = bar_day;
    last_mark_price_ = bar.close;

    if (portfolio_changed) {
        std::vector<Position> pos_snap;
        if (std::abs(position_qty_) > 1e-9) {
            pos_snap.push_back(Position{
                .account = config_.account,
                .con_id = contract_.con_id,
                .symbol = contract_.normalized_symbol(),
                .sec_type = contract_.sec_type,
                .exchange = contract_.exchange,
                .currency = contract_.currency,
                .position = position_qty_,
                .avg_cost = avg_cost_,
                .market_value = position_qty_ * last_mark_price_,
                .daily_pnl = std::nullopt,
                .unrealized_pnl = unrealized_pnl_at(last_mark_price_),
                .realized_pnl = cumulative_realized_pnl_,
            });
        }
        events.emplace_back(PositionEvent{
            .header = EventHeader{.seq = next_event_seq_++, .ts_ms = 0},
            .positions = std::move(pos_snap),
        });
    }

    events.emplace_back(AccountEvent{
        .header = EventHeader{.seq = next_event_seq_++, .ts_ms = 0},
        .account = build_account_summary(last_mark_price_),
    });

    return events;
}

std::vector<BrokerEvent> BacktestBrokerClient::flatten_at_close(const BarData& bar) {
    std::vector<BrokerEvent> events;
    if (std::abs(position_qty_) <= 1e-9) return events;

    for (auto& [_, ord] : orders_) {
        if (!ord.is_terminal()) {
            ord.status = "Cancelled";
            ord.remaining = 0.0;
        }
    }

    OrderRecord close_ord{};
    close_ord.order_id = next_order_id_++;
    close_ord.client_order_id = "backtest:eod-flatten";
    close_ord.account = config_.account;
    close_ord.contract = contract_;
    close_ord.action = position_qty_ > 0.0 ? "SELL" : "BUY";
    close_ord.order_type = "MKT";
    close_ord.total_quantity = std::abs(position_qty_);
    close_ord.remaining = std::abs(position_qty_);
    close_ord.tif = "IOC";
    close_ord.status = "Submitted";
    orders_[close_ord.order_id] = close_ord;

    const double slip = std::max(0.0, config_.slippage_bps) / 10000.0;
    const double fill_px = (close_ord.action == "BUY")
        ? bar.close * (1.0 + slip)
        : bar.close * (1.0 - slip);
    apply_fill(orders_.at(close_ord.order_id), fill_px, bar.time, events);
    last_mark_price_ = bar.close;

    events.emplace_back(PositionEvent{
        .header = EventHeader{.seq = next_event_seq_++, .ts_ms = 0},
        .positions = {},
    });
    return events;
}

EquityPoint BacktestBrokerClient::record_equity_point(const BarData& bar) {
    last_mark_price_ = bar.close;
    const double mkt_val = position_qty_ * bar.close;
    const double equity = cash_ + mkt_val;
    peak_equity_ = std::max(peak_equity_, equity);
    const double dd_pct = peak_equity_ > 0.0
        ? ((peak_equity_ - equity) / peak_equity_) * 100.0
        : 0.0;

    return EquityPoint{
        .time = bar.time,
        .close = bar.close,
        .cash = cash_,
        .position = position_qty_,
        .market_value = mkt_val,
        .equity = equity,
        .realized_pnl = cumulative_realized_pnl_,
        .unrealized_pnl = unrealized_pnl_at(bar.close),
        .drawdown_pct = dd_pct,
    };
}

std::vector<OrderRecord> BacktestBrokerClient::all_orders() const {
    std::vector<OrderRecord> out;
    out.reserve(orders_.size());
    for (const auto& [_, ord] : orders_) {
        out.push_back(ord);
    }
    return out;
}

Result<HealthSnapshot> BacktestBrokerClient::health() {
    HealthSnapshot h{};
    h.connected = true;
    h.server_version = 176;
    h.next_order_id = next_order_id_;
    h.default_account = config_.account;
    h.position_count = std::abs(position_qty_) > 1e-9 ? 1U : 0U;
    h.account_count = 1U;
    h.open_order_count = orders_.size();
    h.execution_count = executions_.size();
    h.risk.trading_enabled = true;
    h.risk.allow_trading = true;
    h.risk.read_only_api = false;
    h.risk.max_order_notional = 1e12;
    h.risk.max_position_size = 1e9;
    return h;
}

Result<std::vector<Position>> BacktestBrokerClient::positions(bool) {
    if (std::abs(position_qty_) <= 1e-9) return std::vector<Position>{};
    return std::vector<Position>{Position{
        .account = config_.account,
        .con_id = contract_.con_id,
        .symbol = contract_.normalized_symbol(),
        .sec_type = contract_.sec_type,
        .exchange = contract_.exchange,
        .currency = contract_.currency,
        .position = position_qty_,
        .avg_cost = avg_cost_,
        .market_value = position_qty_ * last_mark_price_,
        .unrealized_pnl = unrealized_pnl_at(last_mark_price_),
        .realized_pnl = cumulative_realized_pnl_,
    }};
}

Result<RiskSnapshot> BacktestBrokerClient::risk() {
    auto h = health();
    return RiskSnapshot{.risk = h->risk, .pacing = h->pacing};
}

Result<std::string> BacktestBrokerClient::server_time() {
    return std::string("1766842000");
}

Result<std::map<std::string, AccountSummary>> BacktestBrokerClient::accounts(bool) {
    return std::map<std::string, AccountSummary>{
        {config_.account, build_account_summary(last_mark_price_)},
    };
}

Result<PnLSnapshot> BacktestBrokerClient::pnl(std::string_view, bool) {
    PnLSnapshot snap{};
    snap.account = config_.account;
    snap.account_pnl = AccountPnL{
        .account = config_.account,
        .daily_pnl = cumulative_realized_pnl_ + unrealized_pnl_at(last_mark_price_),
        .unrealized_pnl = unrealized_pnl_at(last_mark_price_),
        .realized_pnl = cumulative_realized_pnl_,
    };
    return snap;
}

Result<std::vector<ResolvedContract>> BacktestBrokerClient::resolve_contract(const ContractSpec& spec) {
    ResolvedContract rc{};
    rc.contract = spec;
    if (rc.contract.con_id <= 0) rc.contract.con_id = contract_.con_id;
    if (rc.contract.symbol.empty()) rc.contract.symbol = contract_.normalized_symbol();
    rc.min_tick = config_.min_tick;
    return std::vector<ResolvedContract>{rc};
}

Result<QuoteSnapshot> BacktestBrokerClient::quote_snapshot(const ContractSpec& spec, bool) {
    QuoteSnapshot q{};
    q.symbol = spec.normalized_symbol();
    q.con_id = spec.con_id > 0 ? spec.con_id : contract_.con_id;
    q.bid = last_mark_price_;
    q.ask = last_mark_price_;
    q.last = last_mark_price_;
    q.close = last_mark_price_;
    return q;
}

Result<QuoteStreamHandle> BacktestBrokerClient::subscribe_quote(const QuoteSubscription& sub) {
    QuoteStreamHandle h{};
    h.req_id = next_req_id_++;
    h.streaming = true;
    h.mode = "mkt_data";
    h.symbol = sub.contract.normalized_symbol();
    return h;
}

Result<void> BacktestBrokerClient::unsubscribe_quote(int) {
    return {};
}

Result<BarsResponse> BacktestBrokerClient::fetch_bars(const BarsRequest& req) {
    BarsResponse resp{};
    resp.req_id = next_req_id_++;
    resp.streaming = req.keep_up_to_date;
    resp.contract = req.contract;
    resp.bars = warmup_slice_;
    if (!warmup_slice_.empty()) {
        resp.start_date = warmup_slice_.front().time;
        resp.end_date = warmup_slice_.back().time;
    }
    return resp;
}

Result<void> BacktestBrokerClient::unsubscribe_bars(int) {
    return {};
}

Result<PlaceOrderResult> BacktestBrokerClient::place_order(const OrderRequest& req) {
    if (req.quantity <= 0.0 || !std::isfinite(req.quantity)) {
        return std::unexpected("order quantity must be positive and finite");
    }

    const long parent_id = next_order_id_++;
    PlaceOrderResult res{};
    res.order_id = parent_id;
    res.client_order_id = req.client_order_id;
    res.status = "Submitted";

    OrderRecord parent{};
    parent.order_id = parent_id;
    parent.client_order_id = req.client_order_id;
    parent.account = config_.account;
    parent.contract = req.contract;
    if (parent.contract.con_id <= 0) parent.contract.con_id = contract_.con_id;
    parent.action = to_upper_ascii(req.action);
    parent.order_type = to_upper_ascii(req.order_type);
    parent.total_quantity = req.quantity;
    parent.remaining = req.quantity;
    parent.limit_price = req.limit_price;
    parent.stop_price = req.stop_price;
    parent.tif = to_upper_ascii(req.tif);
    parent.status = "Submitted";
    orders_[parent_id] = parent;
    res.orders.push_back(parent);

    const std::string exit_action = (parent.action == "BUY") ? "SELL" : "BUY";
    if (req.take_profit_price.has_value()) {
        const long tp_id = next_order_id_++;
        res.take_profit_order_id = tp_id;
        OrderRecord tp{};
        tp.order_id = tp_id;
        tp.parent_id = parent_id;
        tp.client_order_id = req.client_order_id + ":tp";
        tp.account = config_.account;
        tp.contract = parent.contract;
        tp.action = exit_action;
        tp.order_type = "LMT";
        tp.total_quantity = req.quantity;
        tp.remaining = req.quantity;
        tp.limit_price = req.take_profit_price;
        tp.tif = to_upper_ascii(req.child_tif);
        tp.status = "PreSubmitted";
        tp.is_bracket_exit_leg = true;
        orders_[tp_id] = tp;
        res.orders.push_back(tp);
    }

    if (req.stop_loss_price.has_value()) {
        const long sl_id = next_order_id_++;
        res.stop_loss_order_id = sl_id;
        OrderRecord sl{};
        sl.order_id = sl_id;
        sl.parent_id = parent_id;
        sl.client_order_id = req.client_order_id + ":sl";
        sl.account = config_.account;
        sl.contract = parent.contract;
        sl.action = exit_action;
        sl.order_type = req.stop_loss_limit_price.has_value() ? "STP LMT" : "STP";
        sl.total_quantity = req.quantity;
        sl.remaining = req.quantity;
        sl.stop_price = req.stop_loss_price;
        sl.limit_price = req.stop_loss_limit_price;
        sl.tif = to_upper_ascii(req.child_tif);
        sl.status = "PreSubmitted";
        sl.is_bracket_exit_leg = true;
        orders_[sl_id] = sl;
        res.orders.push_back(sl);
    }

    return res;
}

Result<CancelOrderResult> BacktestBrokerClient::cancel_order(long order_id) {
    const auto it = orders_.find(order_id);
    if (it == orders_.end()) {
        return std::unexpected("unknown order_id: " + std::to_string(order_id));
    }
    it->second.status = "Cancelled";
    it->second.remaining = 0.0;
    for (auto& [_, child] : orders_) {
        if (child.parent_id == order_id && !child.is_terminal()) {
            child.status = "Cancelled";
            child.remaining = 0.0;
        }
    }
    return CancelOrderResult{.order_id = order_id, .status = "Cancelled"};
}

Result<void> BacktestBrokerClient::global_cancel() {
    for (auto& [_, ord] : orders_) {
        if (!ord.is_terminal()) {
            ord.status = "Cancelled";
            ord.remaining = 0.0;
        }
    }
    return {};
}

Result<std::vector<OrderRecord>> BacktestBrokerClient::open_orders(bool, bool) {
    return all_orders();
}

Result<std::vector<ExecutionRecord>> BacktestBrokerClient::executions(const ExecutionsFilter&, bool) {
    return executions_;
}

Result<std::unique_ptr<EventStream>> BacktestBrokerClient::subscribe_events(
    const std::vector<std::string>&,
    const std::vector<std::string>&) {
    return std::unexpected("BacktestBrokerClient uses synchronous process_event() stepping");
}

Result<BacktestResult> run_backtest(
    Strategy& strategy,
    const ContractSpec& contract,
    std::span<const BarData> bars,
    const BacktestConfig& config) {
    if (config.initial_cash <= 0.0 || !std::isfinite(config.initial_cash)) {
        return std::unexpected("initial_cash must be positive and finite");
    }
    if (bars.size() <= config.warmup_bars) {
        return std::unexpected(
            "bars.size() (" + std::to_string(bars.size()) +
            ") must exceed warmup_bars (" + std::to_string(config.warmup_bars) + ")");
    }

    ContractSpec pinned = contract;
    if (pinned.con_id <= 0) pinned.con_id = config.con_id;

    std::vector<BarData> warmup_slice(
        bars.begin(),
        bars.begin() + static_cast<std::ptrdiff_t>(config.warmup_bars));
    BacktestBrokerClient broker(pinned, std::move(warmup_slice), config);

    std::int64_t sim_clock_ms = 1700000000000LL;
    EngineConfig engine_cfg{};
    engine_cfg.stream_bars_are_final = true;
    engine_cfg.clock = [&sim_clock_ms] { return sim_clock_ms; };

    StrategyEngine engine(broker, std::move(engine_cfg));
    if (auto added = engine.add_strategy(std::make_unique<BorrowedStrategyProxy>(strategy)); !added) {
        return std::unexpected(added.error());
    }
    if (auto init = engine.initialize(); !init) {
        return std::unexpected(init.error());
    }

    BacktestResult out{};
    const std::size_t traded_count = bars.size() - config.warmup_bars;
    out.equity_curve.reserve(traded_count);

    for (std::size_t i = config.warmup_bars; i < bars.size(); ++i) {
        sim_clock_ms += 60000LL;
        const BarData& bar = bars[i];

        // 1. Fill any working orders submitted on prior bars against bar[i] OHLC.
        const auto fill_events = broker.on_next_bar(bar);
        for (const auto& ev : fill_events) {
            engine.process_event(ev);
        }

        // 2. Deliver bar[i] close to the strategy (new orders queue for bar[i + 1]).
        engine.process_event(BarEvent{
            .header = EventHeader{.seq = static_cast<std::uint64_t>(i), .ts_ms = sim_clock_ms},
            .req_id = 0,
            .contract = pinned,
            .symbol = pinned.normalized_symbol(),
            .bar = bar,
            .closed = true,
        });

        // 3. Optionally flatten at the final bar's close.
        if (config.flatten_on_finish && (i + 1 == bars.size())) {
            const auto close_events = broker.flatten_at_close(bar);
            for (const auto& ev : close_events) {
                engine.process_event(ev);
            }
        }

        out.equity_curve.push_back(broker.record_equity_point(bar));
    }

    engine.shutdown();

    out.executions = broker.all_executions();
    out.orders = broker.all_orders();

    // Compute performance summary metrics
    BacktestMetrics m{};
    m.initial_equity = config.initial_cash;
    m.final_equity = out.equity_curve.empty() ? config.initial_cash : out.equity_curve.back().equity;
    m.total_return_pct = ((m.final_equity / m.initial_equity) - 1.0) * 100.0;

    const double first_price = bars[config.warmup_bars].open > 0.0
        ? bars[config.warmup_bars].open
        : bars[config.warmup_bars].close;
    const double last_price = bars.back().close;
    if (first_price > 0.0) {
        m.buy_and_hold_return_pct = ((last_price / first_price) - 1.0) * 100.0;
    }

    m.total_bars = bars.size();
    m.warmup_bars = config.warmup_bars;
    m.traded_bars = out.equity_curve.size();
    m.total_fills = out.executions.size();
    m.total_commissions = broker.total_commissions();

    if (!out.equity_curve.empty()) {
        std::vector<double> bar_returns;
        bar_returns.reserve(out.equity_curve.size());
        double prev_eq = config.initial_cash;
        double sum_eq = 0.0;
        double max_dd = 0.0;
        for (const auto& pt : out.equity_curve) {
            const double r = prev_eq > 0.0 ? ((pt.equity / prev_eq) - 1.0) : 0.0;
            bar_returns.push_back(r);
            prev_eq = pt.equity;
            sum_eq += pt.equity;
            max_dd = std::max(max_dd, pt.drawdown_pct);
        }
        m.max_drawdown_pct = max_dd;

        const double avg_eq = sum_eq / static_cast<double>(out.equity_curve.size());
        if (avg_eq > 0.0) {
            m.turnover = broker.total_traded_notional() / avg_eq;
        }

        const double ann_factor = std::max(1.0, config.bars_per_year);
        const double n = static_cast<double>(bar_returns.size());
        if (n > 0.0 && m.final_equity > 0.0) {
            m.annualized_return_pct =
                (std::pow(m.final_equity / m.initial_equity, ann_factor / n) - 1.0) * 100.0;
        }

        if (bar_returns.size() >= 2) {
            const double mean_r =
                std::accumulate(bar_returns.begin(), bar_returns.end(), 0.0) / n;
            double var_sum = 0.0;
            double downside_sum = 0.0;
            for (const double r : bar_returns) {
                const double d = r - mean_r;
                var_sum += d * d;
                if (r < 0.0) downside_sum += r * r;
            }
            const double std_r = std::sqrt(var_sum / (n - 1.0));
            const double down_std_r = std::sqrt(downside_sum / n);

            m.annualized_volatility_pct = std_r * std::sqrt(ann_factor) * 100.0;
            if (std_r > 1e-12) {
                m.sharpe_ratio = (mean_r / std_r) * std::sqrt(ann_factor);
            }
            if (down_std_r > 1e-12) {
                m.sortino_ratio = (mean_r / down_std_r) * std::sqrt(ann_factor);
            }
        }

        if (m.max_drawdown_pct > 1e-9) {
            m.calmar_ratio = m.annualized_return_pct / m.max_drawdown_pct;
        }
    }

    out.metrics = m;
    return out;
}

Result<BacktestResult> run_backtest(
    std::unique_ptr<Strategy> strategy,
    const ContractSpec& contract,
    std::span<const BarData> bars,
    const BacktestConfig& config) {
    if (!strategy) {
        return std::unexpected("run_backtest requires a non-null Strategy");
    }
    return run_backtest(*strategy, contract, bars, config);
}

} // namespace strategy
