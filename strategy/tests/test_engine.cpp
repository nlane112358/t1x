#include "mock_broker_client.hpp"
#include "strategy/engine.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace std::chrono_literals;
using namespace strategy;
using strategy::testing_util::MockBrokerClient;

namespace {

BarData make_bar(std::string time, double close) {
    return BarData{
        .time = std::move(time),
        .open = close - 0.5,
        .high = close + 1.0,
        .low = close - 1.0,
        .close = close,
        .volume = 1000.0,
        .count = 10,
        .wap = close,
    };
}

class RecordingBarStrategy final : public Strategy {
public:
    explicit RecordingBarStrategy(std::string id, std::string symbol)
        : id_(std::move(id)),
          contract_(ContractSpec::stock(std::move(symbol))) {}

    std::string_view id() const noexcept override { return id_; }

    SubscriptionPlan subscriptions() const override {
        return SubscriptionPlan{
            .contracts = {contract_},
            .quotes = {QuoteSubscription{.contract = contract_}},
            .bars = {BarSubscription{
                .contract = contract_,
                .duration = "1 D",
                .bar_size = "5 mins",
                .keep_up_to_date = true,
                .emit_on_bar_close = true,
            }},
        };
    }

    void on_start(StrategyContext& ctx) override {
        ++starts;
        pinned_con_id = ctx.resolved_contract(contract_.symbol)->contract.con_id;
    }

    void on_stop(StrategyContext&) override { ++stops; }

    void on_warmup_bars(
        StrategyContext&,
        const ContractSpec&,
        std::span<const BarData> bars) override {
        warmup_bars.assign(bars.begin(), bars.end());
    }

    void on_bar(StrategyContext& ctx, const BarEvent& event) override {
        closed_bars.push_back(event.bar);
        history_size_on_last_bar = ctx.closed_bars(contract_.symbol).size();
    }

    void on_bar_update(StrategyContext&, const BarEvent& event) override {
        forming_updates.push_back(event.bar);
    }

    void on_tick(StrategyContext&, const TickEvent& event) override {
        ticks.push_back(event);
        tick_count.fetch_add(1);
    }

    void on_order_status(StrategyContext&, const OrderRecord& order) override {
        order_updates.push_back(order);
    }

    void on_execution(StrategyContext&, const ExecutionRecord& execution) override {
        executions.push_back(execution);
    }

    void on_commission(StrategyContext&, const CommissionEvent& commission) override {
        commissions.push_back(commission);
    }

    void on_connection(StrategyContext&, const ConnectionEvent& event) override {
        connections.push_back(event);
    }

    void on_risk(StrategyContext&, const RiskEvent& event) override {
        risk_events.push_back(event);
    }

    void on_timer(StrategyContext&) override {
        timer_ticks.fetch_add(1);
    }

    std::string id_;
    ContractSpec contract_;
    int starts = 0;
    int stops = 0;
    std::int64_t pinned_con_id = 0;
    std::size_t history_size_on_last_bar = 0;
    std::vector<BarData> warmup_bars{};
    std::vector<BarData> closed_bars{};
    std::vector<BarData> forming_updates{};
    std::vector<TickEvent> ticks{};
    std::vector<OrderRecord> order_updates{};
    std::vector<ExecutionRecord> executions{};
    std::vector<CommissionEvent> commissions{};
    std::vector<ConnectionEvent> connections{};
    std::vector<RiskEvent> risk_events{};
    std::atomic<int> tick_count{0};
    std::atomic<int> timer_ticks{0};
};

class OrderSubmittingStrategy final : public Strategy {
public:
    OrderSubmittingStrategy(std::string id, std::string symbol, bool submit_on_start = true)
        : id_(std::move(id)),
          contract_(ContractSpec::stock(std::move(symbol))),
          submit_on_start_(submit_on_start) {}

    std::string_view id() const noexcept override { return id_; }

    SubscriptionPlan subscriptions() const override {
        return SubscriptionPlan{.contracts = {contract_}};
    }

    void on_start(StrategyContext& ctx) override {
        reclaimed_working_on_start = ctx.working_orders(/*only_this_strategy=*/true).size();
        total_working_on_start = ctx.working_orders(/*only_this_strategy=*/false).size();
        if (submit_on_start_) {
            auto res = ctx.submit_order(
                OrderBuilder::buy(contract_, 10.0)
                    .limit(ctx.round_to_min_tick(150.126, contract_))
                    .build());
            if (res) submitted_order_id = res->order_id;
        }
    }

    void on_order_status(StrategyContext&, const OrderRecord& ord) override {
        seen_order_refs.push_back(ord.client_order_id);
    }

    void on_commission(StrategyContext&, const CommissionEvent& comm) override {
        seen_commissions.push_back(comm);
    }

    std::string id_;
    ContractSpec contract_;
    bool submit_on_start_ = true;
    std::size_t reclaimed_working_on_start = 0;
    std::size_t total_working_on_start = 0;
    long submitted_order_id = 0;
    std::vector<std::string> seen_order_refs{};
    std::vector<CommissionEvent> seen_commissions{};
};

class AuditObserverStrategy final : public Strategy {
public:
    std::string_view id() const noexcept override { return "audit"; }
    bool receive_unowned_orders() const noexcept override { return true; }

    void on_order_status(StrategyContext&, const OrderRecord& ord) override {
        all_order_refs.push_back(ord.client_order_id);
    }

    void on_commission(StrategyContext&, const CommissionEvent& comm) override {
        all_commissions.push_back(comm);
    }

    std::vector<std::string> all_order_refs{};
    std::vector<CommissionEvent> all_commissions{};
};

class ThrowingTickStrategy final : public Strategy {
public:
    std::string_view id() const noexcept override { return "buggy"; }

    SubscriptionPlan subscriptions() const override {
        return SubscriptionPlan{
            .contracts = {ContractSpec::stock("AAPL")},
            .quotes = {QuoteSubscription{.contract = ContractSpec::stock("AAPL")}},
        };
    }

    void on_start(StrategyContext& ctx) override {
        (void)ctx.submit_order(
            OrderBuilder::buy(ContractSpec::stock("AAPL"), 5.0).limit(180.0).build());
    }

    void on_tick(StrategyContext&, const TickEvent&) override {
        throw std::runtime_error("simulated indicator divide-by-zero");
    }
};

} // namespace

TEST(StrategyEngineTest, WarmupHoldsFormingTailAndEmitsOnBarOnlyWhenBarCloses) {
    MockBrokerClient client;
    client.register_contract("SPY", 756733, 0.01);
    client.set_warmup_bars("SPY", {
        make_bar("20261227 09:50:00", 590.0),
        make_bar("20261227 09:55:00", 591.0),
        make_bar("20261227 10:00:00", 592.0), // forming tail
    });

    StrategyEngine engine(client);
    auto strat_ptr = std::make_unique<RecordingBarStrategy>("spy-bars", "SPY");
    auto* strat = strat_ptr.get();
    ASSERT_TRUE(engine.add_strategy(std::move(strat_ptr)).has_value());
    ASSERT_TRUE(engine.initialize().has_value());

    EXPECT_EQ(strat->starts, 1);
    EXPECT_EQ(strat->pinned_con_id, 756733);
    ASSERT_EQ(client.bar_requests.size(), 1U);
    EXPECT_EQ(client.bar_requests[0].second.contract.con_id, 756733);

    // Warmup delivered only the 2 completed bars; 10:00:00 is held as forming.
    ASSERT_EQ(strat->warmup_bars.size(), 2U);
    EXPECT_EQ(strat->warmup_bars[0].time, "20261227 09:50:00");
    EXPECT_EQ(strat->warmup_bars[1].time, "20261227 09:55:00");
    EXPECT_TRUE(strat->closed_bars.empty());

    const int bar_req_id = client.bar_requests[0].first;

    // Intrabar updates on 10:00:00 fire on_bar_update, NOT on_bar.
    engine.process_event(BarEvent{
        .req_id = bar_req_id,
        .symbol = "SPY",
        .bar = make_bar("20261227 10:00:00", 593.5),
    });
    EXPECT_TRUE(strat->closed_bars.empty());
    ASSERT_EQ(strat->forming_updates.size(), 1U);
    EXPECT_DOUBLE_EQ(strat->forming_updates[0].close, 593.5);

    // New timestamp 10:05:00 closes 10:00:00 at 593.5 and starts forming 10:05:00.
    engine.process_event(BarEvent{
        .req_id = bar_req_id,
        .symbol = "SPY",
        .bar = make_bar("20261227 10:05:00", 594.0),
    });
    ASSERT_EQ(strat->closed_bars.size(), 1U);
    EXPECT_EQ(strat->closed_bars[0].time, "20261227 10:00:00");
    EXPECT_DOUBLE_EQ(strat->closed_bars[0].close, 593.5);
    EXPECT_EQ(strat->history_size_on_last_bar, 3U);
    ASSERT_EQ(strat->forming_updates.size(), 2U);
    EXPECT_EQ(strat->forming_updates[1].time, "20261227 10:05:00");

    engine.shutdown();
    EXPECT_EQ(strat->stops, 1);
    EXPECT_EQ(client.unsubscribed_bars.size(), 1U);
    EXPECT_EQ(client.unsubscribed_quotes.size(), 1U);
}

TEST(StrategyEngineTest, IsolatesMultiStrategyOrdersReclaimsAcrossRestartAndEnrichesCommissions) {
    MockBrokerClient client;
    client.register_contract("AAPL", 265598, 0.01);
    client.register_contract("MSFT", 272093, 0.01);

    // Simulate a working order left behind by a previous run of "alpha" plus one from "beta".
    OrderRecord prior_alpha{};
    prior_alpha.order_id = 500;
    prior_alpha.client_order_id = "alpha:prior-1";
    prior_alpha.contract = ContractSpec::stock("AAPL");
    prior_alpha.contract.con_id = 265598;
    prior_alpha.action = "BUY";
    prior_alpha.order_type = "LMT";
    prior_alpha.total_quantity = 20.0;
    prior_alpha.remaining = 20.0;
    prior_alpha.status = "Submitted";

    OrderRecord prior_beta = prior_alpha;
    prior_beta.order_id = 501;
    prior_beta.client_order_id = "beta:prior-1";
    prior_beta.contract = ContractSpec::stock("MSFT");
    prior_beta.contract.con_id = 272093;

    OrderRecord filled_old = prior_alpha;
    filled_old.order_id = 499;
    filled_old.client_order_id = "alpha:filled-0";
    filled_old.status = "Filled";
    filled_old.filled = 20.0;
    filled_old.remaining = 0.0;

    client.open_orders_state = {prior_alpha, prior_beta, filled_old};

    EngineConfig cfg{};
    cfg.clock = [] { return std::int64_t{1700000000000LL}; };
    StrategyEngine engine(client, cfg);

    auto alpha_ptr = std::make_unique<OrderSubmittingStrategy>("alpha", "AAPL", /*submit_on_start=*/true);
    auto beta_ptr = std::make_unique<OrderSubmittingStrategy>("beta", "MSFT", /*submit_on_start=*/false);
    auto audit_ptr = std::make_unique<AuditObserverStrategy>();
    auto* alpha = alpha_ptr.get();
    auto* beta = beta_ptr.get();
    auto* audit = audit_ptr.get();

    ASSERT_TRUE(engine.add_strategy(std::move(alpha_ptr)).has_value());
    ASSERT_TRUE(engine.add_strategy(std::move(beta_ptr)).has_value());
    ASSERT_TRUE(engine.add_strategy(std::move(audit_ptr)).has_value());
    ASSERT_TRUE(engine.initialize().has_value());

    // Both alpha and beta reclaimed ONLY their own non-terminal working order (ignoring Filled 499).
    EXPECT_EQ(alpha->reclaimed_working_on_start, 1U);
    EXPECT_EQ(alpha->total_working_on_start, 2U);
    EXPECT_EQ(beta->reclaimed_working_on_start, 1U);

    // Alpha's newly submitted order had con_id pinned, limit rounded to 0.01, and "alpha:" prefix.
    ASSERT_EQ(client.placed_orders.size(), 1U);
    EXPECT_EQ(client.placed_orders[0].contract.con_id, 265598);
    EXPECT_DOUBLE_EQ(*client.placed_orders[0].limit_price, 150.13);
    EXPECT_TRUE(client.placed_orders[0].client_order_id.starts_with("alpha:"));

    // Order status & execution + commission for alpha's order go ONLY to alpha and audit, NOT beta.
    OrderRecord status_upd{};
    status_upd.order_id = alpha->submitted_order_id;
    status_upd.client_order_id = client.placed_orders[0].client_order_id;
    status_upd.contract = client.placed_orders[0].contract;
    status_upd.status = "Filled";
    status_upd.filled = 10.0;
    engine.process_event(OrderStatusEvent{.order = status_upd});

    ExecutionRecord exec{};
    exec.exec_id = "exec-99";
    exec.order_id = alpha->submitted_order_id;
    exec.client_order_id = client.placed_orders[0].client_order_id;
    exec.contract = client.placed_orders[0].contract;
    exec.side = "BOT";
    exec.shares = 10.0;
    exec.price = 150.12;
    engine.process_event(ExecutionEvent{.execution = exec});
    engine.process_event(CommissionEvent{
        .exec_id = "exec-99",
        .currency = "USD",
        .commission_and_fees = 1.25,
        .realized_pnl = 0.0,
    });

    EXPECT_EQ(alpha->seen_order_refs.size(), 1U);
    EXPECT_TRUE(beta->seen_order_refs.empty());
    EXPECT_EQ(audit->all_order_refs.size(), 1U);

    ASSERT_EQ(alpha->seen_commissions.size(), 1U);
    ASSERT_TRUE(alpha->seen_commissions[0].execution.has_value());
    EXPECT_DOUBLE_EQ(alpha->seen_commissions[0].execution->price, 150.12);
    EXPECT_TRUE(beta->seen_commissions.empty());
    EXPECT_EQ(audit->all_commissions.size(), 1U);
}

TEST(StrategyEngineTest, ResubscribesStreamsOnGatewayReconnectAndResyncsOnSubscriberLag) {
    MockBrokerClient client;
    client.register_contract("SPY", 756733, 0.01);
    client.set_warmup_bars("SPY", {
        make_bar("20261227 09:55:00", 590.0),
        make_bar("20261227 10:00:00", 591.0),
    });

    StrategyEngine engine(client);
    auto strat_ptr = std::make_unique<RecordingBarStrategy>("spy", "SPY");
    auto* strat = strat_ptr.get();
    ASSERT_TRUE(engine.add_strategy(std::move(strat_ptr)).has_value());
    ASSERT_TRUE(engine.initialize().has_value());

    EXPECT_EQ(client.subscribed_quotes.size(), 1U);
    EXPECT_EQ(client.bar_requests.size(), 1U);
    const std::size_t pos_calls_before = client.positions_calls;

    // Simulate gateway disconnect and fresh TwsSession reconnect where 10:00 closed during outage.
    engine.process_event(ConnectionEvent{.connected = false, .message = "disconnected"});
    client.set_warmup_bars("SPY", {
        make_bar("20261227 09:55:00", 590.0),
        make_bar("20261227 10:00:00", 591.5),
        make_bar("20261227 10:05:00", 592.0),
    });
    engine.process_event(ConnectionEvent{
        .connected = true,
        .server_version = 176,
        .next_order_id = 2000,
    });

    EXPECT_EQ(client.subscribed_quotes.size(), 2U);
    EXPECT_EQ(client.bar_requests.size(), 2U);
    EXPECT_GT(client.positions_calls, pos_calls_before);
    EXPECT_EQ(strat->connections.size(), 2U);

    // Subscriber lag triggers state reconciliation automatically.
    const std::size_t open_orders_before_lag = client.open_orders_calls;
    engine.process_event(RiskEvent{
        .type = RiskEventType::SubscriberLag,
        .raw_type = "subscriber_lag",
        .dropped_events = 25,
    });
    EXPECT_GT(client.open_orders_calls, open_orders_before_lag);
    EXPECT_EQ(strat->risk_events.size(), 1U);
}

TEST(StrategyEngineTest, FaultIsolatesThrowingStrategyCancelsItsOrdersAndKeepsSiblingsAlive) {
    MockBrokerClient client;
    client.register_contract("AAPL", 265598, 0.01);

    EngineConfig cfg{};
    cfg.error_policy = StrategyErrorPolicy::FaultStrategy;
    cfg.cancel_orders_on_strategy_fault = true;
    StrategyEngine engine(client, cfg);

    auto buggy_ptr = std::make_unique<ThrowingTickStrategy>();
    auto healthy_ptr = std::make_unique<RecordingBarStrategy>("healthy", "AAPL");
    auto* healthy = healthy_ptr.get();

    ASSERT_TRUE(engine.add_strategy(std::move(buggy_ptr)).has_value());
    ASSERT_TRUE(engine.add_strategy(std::move(healthy_ptr)).has_value());
    ASSERT_TRUE(engine.initialize().has_value());
    ASSERT_EQ(client.placed_orders.size(), 1U);

    // Broadcast a symbol-matched AAPL tick (req_id = 0 routes by symbol to both strategies).
    TickEvent tick{};
    tick.symbol = "AAPL";
    tick.con_id = 265598;
    tick.price = 181.0;
    engine.process_event(tick);

    EXPECT_EQ(engine.strategy_state("buggy"), StrategyState::Faulted);
    EXPECT_EQ(engine.strategy_state("healthy"), StrategyState::Running);
    EXPECT_EQ(engine.active_strategy_count(), 1U);
    // Buggy strategy's working order was cancelled automatically upon fault!
    EXPECT_EQ(client.cancelled_order_ids.size(), 1U);
    EXPECT_EQ(healthy->ticks.size(), 1U);

    // Subsequent ticks continue flowing to healthy strategy.
    tick.price = 182.0;
    engine.process_event(tick);
    EXPECT_EQ(healthy->ticks.size(), 2U);
}

TEST(StrategyEngineTest, LiveRunLoopHandlesInitialBackoffStreamReconnectTimersAndCleanStop) {
    MockBrokerClient client;
    client.register_contract("SPY", 756733, 0.01);
    // Start temporarily disconnected so run() exercises its startup retry backoff.
    client.health_state.connected = false;

    EngineConfig cfg{};
    cfg.timer_interval = 25ms;
    cfg.reconnect_backoff_initial = 15ms;
    cfg.reconnect_backoff_max = 50ms;
    StrategyEngine engine(client, cfg);

    auto strat_ptr = std::make_unique<RecordingBarStrategy>("live-spy", "SPY");
    auto* strat = strat_ptr.get();
    ASSERT_TRUE(engine.add_strategy(std::move(strat_ptr)).has_value());

    std::stop_source stop_source;
    Result<void> run_result;
    std::jthread runner([&] {
        run_result = engine.run(stop_source.get_token());
    });

    std::this_thread::sleep_for(40ms);
    {
        std::lock_guard lock(client.mutex_);
        client.health_state.connected = true;
    }

    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (std::chrono::steady_clock::now() < deadline && strat->timer_ticks.load() < 1) {
        std::this_thread::sleep_for(10ms);
    }
    EXPECT_GE(strat->timer_ticks.load(), 1);

    // Drop the active IPC EventStream and verify automatic stream reconnect + event delivery.
    client.drop_active_stream("simulated IPC restart");
    while (std::chrono::steady_clock::now() < deadline) {
        {
            std::lock_guard lock(client.mutex_);
            if (client.subscribe_events_calls >= 2) break;
        }
        std::this_thread::sleep_for(10ms);
    }

    TickEvent tick{};
    tick.symbol = "SPY";
    tick.price = 595.0;
    client.push_stream_event(tick);

    while (std::chrono::steady_clock::now() < deadline && strat->tick_count.load() < 1) {
        std::this_thread::sleep_for(10ms);
    }
    EXPECT_EQ(strat->tick_count.load(), 1);

    stop_source.request_stop();
    runner.join();
    EXPECT_EQ(strat->ticks.size(), 1U);
    EXPECT_TRUE(run_result.has_value()) << run_result.error();
    EXPECT_EQ(strat->stops, 1);
}
