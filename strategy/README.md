# IBKR C++23 Strategy Framework

Object-oriented, polymorphic C++23 strategy runtime designed to connect to the
`broker` NDJSON Unix domain socket (`/run/ibkrd/ibkrd.sock` in Compose or
`/tmp/ibkrd.sock` locally) or to an in-memory `BrokerClient` for deterministic
unit tests and historical replays.

## Object-Oriented Architecture

- **`strategy::Strategy`** ([include/strategy/strategy.hpp](include/strategy/strategy.hpp)):
  Abstract base class for pluggable trading strategies. Concrete subclasses
  declare `id()` and `subscriptions()` and override only the virtual hooks they
  need (`on_start`, `on_warmup_bars`, `on_bar`, `on_bar_update`, `on_tick`,
  `on_order_status`, `on_execution`, `on_commission`, `on_position`,
  `on_account`, `on_account_pnl`, `on_position_pnl`, `on_risk`,
  `on_connection`, `on_timer`, `on_stop`).
- **`strategy::StrategyContext`** ([include/strategy/context.hpp](include/strategy/context.hpp)):
  Polymorphic execution and state facade passed to every `Strategy` callback.
  Exposes resolved contracts, tick-size rounding, rolling closed/forming bars,
  latest quotes, live positions, PnL, strategy-scoped working orders, and
  `submit_order` / `cancel_order` / `cancel_strategy_orders`.
- **`strategy::BrokerClient` & `strategy::EventStream`** ([include/strategy/client.hpp](include/strategy/client.hpp)):
  Transport interface separating strategy logic from wire I/O. Production uses
  `IpcBrokerClient` (two Unix domain sockets: one synchronous RPC connection
  and one push `subscribe` event stream); tests inject a mock/replay client.
- **`strategy::StrategyEngine`** ([include/strategy/engine.hpp](include/strategy/engine.hpp)):
  Hosts one or more polymorphic `Strategy` instances concurrently over a single
  `BrokerClient`. Handles contract resolution, order-ID scoping (`<id>:*`) and
  post-restart order reclamation, bar-close detection (`historicalDataUpdate`),
  automatic stream re-subscription after IB Gateway reconnects, `subscriber_lag`
  resyncs, and per-strategy exception isolation.
- **`strategy::StrategyRegistry`** ([include/strategy/registry.hpp](include/strategy/registry.hpp)):
  Type-safe factory registry (`StrategyRegistrar<T>`) enabling strategies to be
  instantiated dynamically from JSON configuration.

```mermaid
classDiagram
    class Strategy {
        <<abstract>>
        +id() string_view
        +subscriptions() SubscriptionPlan
        +receive_unowned_orders() bool
        +on_start(ctx)
        +on_warmup_bars(ctx, contract, bars)
        +on_bar(ctx, event)
        +on_tick(ctx, event)
        +on_order_status(ctx, order)
        +on_execution(ctx, execution)
        +on_risk(ctx, event)
        +on_stop(ctx)
    }

    class SmaCrossoverStrategy
    class AdaptiveTrendStrategy
    class BayesianMomentumStrategy
    class KalmanIndicatorStrategy
    class MonitorStrategy

    Strategy <|-- SmaCrossoverStrategy
    Strategy <|-- AdaptiveTrendStrategy
    Strategy <|-- BayesianMomentumStrategy
    Strategy <|-- KalmanIndicatorStrategy
    Strategy <|-- MonitorStrategy

    class StrategyRegistry {
        +global() StrategyRegistry
        +register_factory(name, factory)
        +register_type~T~(name)
        +create(name, config)
    }

    class StrategyRegistrar~T~

    StrategyRegistrar ..> StrategyRegistry : registers
    StrategyRegistry ..> Strategy : creates from JSON

    class StrategyContext {
        <<abstract>>
        +is_trading_ready() bool
        +closed_bars(symbol)
        +net_position(contract) double
        +working_orders()
        +submit_order(req)
        +cancel_order(order_id)
        +cancel_strategy_orders()
    }

    class StrategyEngine {
        +add_strategy(strategy)
        +initialize()
        +process_event(event)
        +poll_timers()
        +run(stop_token)
        +shutdown()
    }

    class BrokerClient {
        <<interface>>
        +health()
        +positions(refresh)
        +resolve_contract(spec)
        +fetch_bars(req)
        +place_order(req)
        +cancel_order(order_id)
        +subscribe_events(topics, symbols)
    }

    class EventStream {
        <<interface>>
        +next_event(timeout)
        +close()
    }

    class IpcBrokerClient {
        -int rpc_fd_
        +subscribe_events(topics, symbols)
    }

    class BacktestBrokerClient {
        +on_next_bar(bar)
        +record_equity_point(bar)
    }

    StrategyEngine o-- Strategy : hosts
    StrategyEngine ..> StrategyContext : passes to hooks
    StrategyEngine --> BrokerClient : uses
    BrokerClient ..> EventStream : creates
    BrokerClient <|.. IpcBrokerClient
    BrokerClient <|.. BacktestBrokerClient
```

### Strategy Lifecycle

```mermaid
stateDiagram-v2
    [*] --> Registered : add_strategy
    Registered --> Running : initialize
    Running --> Stopped : shutdown or request_stop
    Running --> Stopped : KillSwitchTripped when configured
    Running --> Faulted : uncaught exception
    Stopped --> [*]
    Faulted --> [*]
```

## Build and Test

```sh
make test
make build
```

## Implementing a Custom Strategy

```cpp
#include "strategy/registry.hpp"
#include "strategy/strategy.hpp"

class MyStrategy final : public strategy::Strategy {
public:
    static strategy::Result<std::unique_ptr<strategy::Strategy>> from_json_config(
        const nlohmann::json& cfg) {
        return std::make_unique<MyStrategy>(cfg.value("symbol", "AAPL"));
    }

    explicit MyStrategy(std::string symbol)
        : contract_(strategy::ContractSpec::stock(std::move(symbol))) {}

    std::string_view id() const noexcept override { return "my-strat"; }

    strategy::SubscriptionPlan subscriptions() const override {
        return {
            .contracts = {contract_},
            .bars = {{.contract = contract_, .duration = "1 D", .bar_size = "5 mins"}},
        };
    }

    void on_bar(strategy::StrategyContext& ctx, const strategy::BarEvent& event) override {
        if (!ctx.is_trading_ready() || ctx.net_position(contract_) != 0.0) return;
        const double price = ctx.round_to_min_tick(event.bar.close, contract_);
        auto order = strategy::OrderBuilder::buy(contract_, 10.0)
            .limit(price)
            .bracket(
                ctx.round_to_min_tick(price * 1.02, contract_),
                ctx.round_to_min_tick(price * 0.99, contract_))
            .build();
        (void)ctx.submit_order(std::move(order));
    }

private:
    strategy::ContractSpec contract_;
};
```

## Running Against `broker`

Single strategy via environment variables:

```sh
IBKRD_SOCKET=/tmp/ibkrd.sock \
STRATEGY_NAME=sma_crossover \
STRATEGY_CONFIG='{"id":"sma-spy","symbol":"SPY","fast_period":10,"slow_period":30,"order_quantity":10}' \
./build/strategy_runner
```

Multiple polymorphic strategies in one process via `STRATEGY_CONFIG`:

```json
{
  "strategies": [
    {"name": "sma_crossover", "config": {"id": "sma-spy", "symbol": "SPY", "fast_period": 10, "slow_period": 30}},
    {"name": "sma_crossover", "config": {"id": "sma-qqq", "symbol": "QQQ", "fast_period": 5, "slow_period": 20}},
    {"name": "monitor", "config": {"id": "audit-log"}}
  ]
}
```
