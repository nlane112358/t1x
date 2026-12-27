#pragma once

#include "strategy/client.hpp"

#include <condition_variable>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace strategy::testing_util {

class SharedEventChannel {
public:
    void push(BrokerEvent event) {
        {
            std::lock_guard lock(mutex_);
            queue_.push_back(std::move(event));
        }
        cv_.notify_all();
    }

    void fail_next(std::string error = "simulated stream disconnect") {
        {
            std::lock_guard lock(mutex_);
            forced_error_ = std::move(error);
        }
        cv_.notify_all();
    }

    void close() {
        {
            std::lock_guard lock(mutex_);
            closed_ = true;
        }
        cv_.notify_all();
    }

    Result<std::optional<BrokerEvent>> pop(std::chrono::milliseconds timeout) {
        std::unique_lock lock(mutex_);
        cv_.wait_for(lock, timeout, [&] {
            return closed_ || forced_error_.has_value() || !queue_.empty();
        });
        if (forced_error_) {
            std::string err = std::move(*forced_error_);
            forced_error_.reset();
            return std::unexpected(std::move(err));
        }
        if (closed_) {
            return std::unexpected("event stream closed");
        }
        if (queue_.empty()) {
            return std::optional<BrokerEvent>(std::nullopt);
        }
        BrokerEvent ev = std::move(queue_.front());
        queue_.pop_front();
        return std::optional<BrokerEvent>(std::move(ev));
    }

private:
    std::mutex mutex_{};
    std::condition_variable cv_{};
    std::deque<BrokerEvent> queue_{};
    std::optional<std::string> forced_error_{};
    bool closed_ = false;
};

class MockEventStream final : public EventStream {
public:
    explicit MockEventStream(std::shared_ptr<SharedEventChannel> channel)
        : channel_(std::move(channel)) {}

    Result<std::optional<BrokerEvent>> next_event(std::chrono::milliseconds timeout) override {
        if (local_closed_) return std::unexpected("event stream closed");
        return channel_->pop(timeout);
    }

    void close() override {
        local_closed_ = true;
        channel_->close();
    }

private:
    std::shared_ptr<SharedEventChannel> channel_;
    bool local_closed_ = false;
};

class MockBrokerClient final : public BrokerClient {
public:
    MockBrokerClient() {
        health_state.connected = true;
        health_state.server_version = 176;
        health_state.next_order_id = 1000;
        health_state.default_account = "DU123456";
        health_state.risk.trading_enabled = true;
        health_state.risk.allow_trading = true;
        health_state.risk.read_only_api = false;
        health_state.risk.max_order_notional = 100000.0;
        health_state.risk.max_position_size = 1000.0;
        health_state.risk.max_daily_drawdown = 2500.0;
        health_state.risk.max_daily_drawdown_pct = 0.05;

        AccountSummary acct{};
        acct.account = "DU123456";
        acct.base_currency = "USD";
        acct.net_liquidation = 100000.0;
        acct.buying_power = 200000.0;
        acct.available_funds = 100000.0;
        accounts_state["DU123456"] = acct;
    }

    void register_contract(
        std::string symbol,
        std::int64_t con_id,
        double min_tick = 0.01,
        std::string exchange = "SMART") {
        std::lock_guard lock(mutex_);
        ResolvedContract rc{};
        rc.contract = ContractSpec::stock(std::move(symbol), std::move(exchange), "USD");
        rc.contract.con_id = con_id;
        rc.min_tick = min_tick;
        contracts_by_symbol[rc.contract.normalized_symbol()] = rc;
    }

    void set_warmup_bars(std::string symbol, std::vector<BarData> bars) {
        std::lock_guard lock(mutex_);
        warmup_bars_by_symbol[to_upper_ascii(symbol)] = std::move(bars);
    }

    void push_stream_event(BrokerEvent event) {
        std::shared_ptr<SharedEventChannel> ch;
        {
            std::lock_guard lock(mutex_);
            if (!active_channel_) {
                active_channel_ = std::make_shared<SharedEventChannel>();
            }
            ch = active_channel_;
        }
        ch->push(std::move(event));
    }

    void drop_active_stream(std::string reason = "IPC socket closed by broker") {
        std::shared_ptr<SharedEventChannel> ch;
        {
            std::lock_guard lock(mutex_);
            ch = std::exchange(active_channel_, nullptr);
        }
        if (ch) ch->fail_next(std::move(reason));
    }

    Result<HealthSnapshot> health() override {
        std::lock_guard lock(mutex_);
        ++health_calls;
        if (health_error) return std::unexpected(*health_error);
        return health_state;
    }

    Result<std::vector<Position>> positions(bool) override {
        std::lock_guard lock(mutex_);
        ++positions_calls;
        return positions_state;
    }

    Result<RiskSnapshot> risk() override {
        std::lock_guard lock(mutex_);
        return RiskSnapshot{.risk = health_state.risk, .pacing = health_state.pacing};
    }

    Result<std::string> server_time() override {
        return std::string("1766842000");
    }

    Result<std::map<std::string, AccountSummary>> accounts(bool) override {
        std::lock_guard lock(mutex_);
        return accounts_state;
    }

    Result<PnLSnapshot> pnl(std::string_view account, bool) override {
        std::lock_guard lock(mutex_);
        PnLSnapshot snap = pnl_state;
        if (snap.account.empty()) {
            snap.account = account.empty() ? health_state.default_account : std::string(account);
        }
        return snap;
    }

    Result<std::vector<ResolvedContract>> resolve_contract(const ContractSpec& contract) override {
        std::lock_guard lock(mutex_);
        resolved_requests.push_back(contract);
        const std::string sym = contract.normalized_symbol();
        if (const auto it = contracts_by_symbol.find(sym); it != contracts_by_symbol.end()) {
            return std::vector<ResolvedContract>{it->second};
        }
        if (contract.con_id > 0) {
            for (const auto& [_, rc] : contracts_by_symbol) {
                if (rc.contract.con_id == contract.con_id) {
                    return std::vector<ResolvedContract>{rc};
                }
            }
        }
        if (auto_resolve_unknown_contracts && (!sym.empty() || contract.con_id > 0)) {
            ResolvedContract rc{};
            rc.contract = contract;
            if (rc.contract.con_id <= 0) {
                rc.contract.con_id = next_auto_conid_++;
            }
            rc.min_tick = 0.01;
            if (!sym.empty()) contracts_by_symbol[sym] = rc;
            return std::vector<ResolvedContract>{rc};
        }
        return std::unexpected("contract not found: " + sym);
    }

    Result<QuoteSnapshot> quote_snapshot(const ContractSpec& contract, bool) override {
        std::lock_guard lock(mutex_);
        const std::string sym = contract.normalized_symbol();
        if (const auto it = quotes_by_symbol.find(sym); it != quotes_by_symbol.end()) {
            return it->second;
        }
        return std::unexpected("no quote for " + sym);
    }

    Result<QuoteStreamHandle> subscribe_quote(const QuoteSubscription& sub) override {
        std::lock_guard lock(mutex_);
        const int req_id = next_req_id_++;
        subscribed_quotes.push_back({req_id, sub});
        QuoteStreamHandle handle{};
        handle.req_id = req_id;
        handle.streaming = true;
        handle.mode = sub.tick_by_tick.empty() ? "mkt_data" : "tick_by_tick";
        handle.tick_type = sub.tick_by_tick;
        handle.symbol = sub.contract.normalized_symbol();
        return handle;
    }

    Result<void> unsubscribe_quote(int req_id) override {
        std::lock_guard lock(mutex_);
        unsubscribed_quotes.push_back(req_id);
        return {};
    }

    Result<BarsResponse> fetch_bars(const BarsRequest& req) override {
        std::lock_guard lock(mutex_);
        const int req_id = next_req_id_++;
        bar_requests.push_back({req_id, req});
        BarsResponse resp{};
        resp.req_id = req_id;
        resp.streaming = req.keep_up_to_date;
        resp.contract = req.contract;
        if (const auto it = warmup_bars_by_symbol.find(req.contract.normalized_symbol());
            it != warmup_bars_by_symbol.end()) {
            resp.bars = it->second;
        }
        return resp;
    }

    Result<void> unsubscribe_bars(int req_id) override {
        std::lock_guard lock(mutex_);
        unsubscribed_bars.push_back(req_id);
        return {};
    }

    Result<PlaceOrderResult> place_order(const OrderRequest& req) override {
        std::lock_guard lock(mutex_);
        if (place_order_error) return std::unexpected(*place_order_error);
        placed_orders.push_back(req);

        const long parent_id = next_order_id_++;
        PlaceOrderResult res{};
        res.order_id = parent_id;
        res.client_order_id = req.client_order_id;
        res.status = "PendingSubmit";

        OrderRecord parent{};
        parent.order_id = parent_id;
        parent.client_order_id = req.client_order_id;
        parent.account = req.account.empty() ? health_state.default_account : req.account;
        parent.contract = req.contract;
        parent.action = req.action;
        parent.order_type = req.order_type;
        parent.total_quantity = req.quantity;
        parent.remaining = req.quantity;
        parent.limit_price = req.limit_price;
        parent.stop_price = req.stop_price;
        parent.tif = req.tif;
        parent.status = "PendingSubmit";
        res.orders.push_back(parent);
        open_orders_state.push_back(parent);

        const std::string exit_action = (req.action == "BUY") ? "SELL" : "BUY";
        if (req.take_profit_price) {
            const long tp_id = next_order_id_++;
            res.take_profit_order_id = tp_id;
            OrderRecord tp{};
            tp.order_id = tp_id;
            tp.parent_id = parent_id;
            tp.client_order_id = req.client_order_id + ":tp";
            tp.account = parent.account;
            tp.contract = req.contract;
            tp.action = exit_action;
            tp.order_type = "LMT";
            tp.total_quantity = req.quantity;
            tp.remaining = req.quantity;
            tp.limit_price = req.take_profit_price;
            tp.tif = req.child_tif;
            tp.status = "PendingSubmit";
            tp.is_bracket_exit_leg = true;
            res.orders.push_back(tp);
            open_orders_state.push_back(tp);
        }
        if (req.stop_loss_price) {
            const long sl_id = next_order_id_++;
            res.stop_loss_order_id = sl_id;
            OrderRecord sl{};
            sl.order_id = sl_id;
            sl.parent_id = parent_id;
            sl.client_order_id = req.client_order_id + ":sl";
            sl.account = parent.account;
            sl.contract = req.contract;
            sl.action = exit_action;
            sl.order_type = req.stop_loss_limit_price ? "STP LMT" : "STP";
            sl.total_quantity = req.quantity;
            sl.remaining = req.quantity;
            sl.stop_price = req.stop_loss_price;
            sl.limit_price = req.stop_loss_limit_price;
            sl.tif = req.child_tif;
            sl.status = "PendingSubmit";
            sl.is_bracket_exit_leg = true;
            res.orders.push_back(sl);
            open_orders_state.push_back(sl);
        }
        return res;
    }

    Result<CancelOrderResult> cancel_order(long order_id) override {
        std::lock_guard lock(mutex_);
        cancelled_order_ids.push_back(order_id);
        for (auto& ord : open_orders_state) {
            if (ord.order_id == order_id || (ord.parent_id == order_id && !ord.is_terminal())) {
                ord.status = "Cancelled";
                ord.remaining = 0.0;
            }
        }
        return CancelOrderResult{.order_id = order_id, .status = "CancelRequested"};
    }

    Result<void> global_cancel() override {
        std::lock_guard lock(mutex_);
        ++global_cancel_calls;
        return {};
    }

    Result<std::vector<OrderRecord>> open_orders(bool, bool) override {
        std::lock_guard lock(mutex_);
        ++open_orders_calls;
        return open_orders_state;
    }

    Result<std::vector<ExecutionRecord>> executions(const ExecutionsFilter&, bool) override {
        std::lock_guard lock(mutex_);
        return executions_state;
    }

    Result<std::unique_ptr<EventStream>> subscribe_events(
        const std::vector<std::string>&,
        const std::vector<std::string>&) override {
        std::lock_guard lock(mutex_);
        ++subscribe_events_calls;
        if (subscribe_events_error) {
            return std::unexpected(*subscribe_events_error);
        }
        if (!active_channel_) {
            active_channel_ = std::make_shared<SharedEventChannel>();
        }
        return std::make_unique<MockEventStream>(active_channel_);
    }

    mutable std::mutex mutex_{};
    HealthSnapshot health_state{};
    std::optional<std::string> health_error{};
    std::optional<std::string> place_order_error{};
    std::optional<std::string> subscribe_events_error{};
    bool auto_resolve_unknown_contracts = true;

    std::vector<Position> positions_state{};
    std::map<std::string, AccountSummary> accounts_state{};
    PnLSnapshot pnl_state{};
    std::vector<OrderRecord> open_orders_state{};
    std::vector<ExecutionRecord> executions_state{};
    std::unordered_map<std::string, ResolvedContract> contracts_by_symbol{};
    std::unordered_map<std::string, QuoteSnapshot> quotes_by_symbol{};
    std::unordered_map<std::string, std::vector<BarData>> warmup_bars_by_symbol{};

    std::vector<ContractSpec> resolved_requests{};
    std::vector<std::pair<int, QuoteSubscription>> subscribed_quotes{};
    std::vector<int> unsubscribed_quotes{};
    std::vector<std::pair<int, BarsRequest>> bar_requests{};
    std::vector<int> unsubscribed_bars{};
    std::vector<OrderRequest> placed_orders{};
    std::vector<long> cancelled_order_ids{};

    std::size_t health_calls = 0;
    std::size_t positions_calls = 0;
    std::size_t open_orders_calls = 0;
    std::size_t subscribe_events_calls = 0;
    std::size_t global_cancel_calls = 0;

private:
    int next_req_id_ = 100;
    long next_order_id_ = 1000;
    std::int64_t next_auto_conid_ = 900000;
    std::shared_ptr<SharedEventChannel> active_channel_{};
};

} // namespace strategy::testing_util
