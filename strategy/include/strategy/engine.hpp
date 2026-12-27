#pragma once

#include "strategy/client.hpp"
#include "strategy/strategy.hpp"
#include "strategy/types.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace strategy {

enum class StrategyState {
    Registered,
    Running,
    Stopped,
    Faulted,
};

enum class StrategyErrorPolicy {
    FaultStrategy, // Isolate the throwing strategy and keep sibling strategies running
    AbortEngine,   // Stop the entire engine when any strategy throws
};

struct EngineConfig {
    std::chrono::milliseconds timer_interval{1000};
    std::chrono::milliseconds reconnect_backoff_initial{500};
    std::chrono::milliseconds reconnect_backoff_max{15000};
    bool require_trading_enabled = false;
    bool cancel_orders_on_shutdown = false;
    bool cancel_orders_on_strategy_fault = true;
    bool stop_strategies_on_kill_switch = false;
    bool stream_bars_are_final = false; // True in historical backtests where each BarEvent is already closed
    StrategyErrorPolicy error_policy = StrategyErrorPolicy::FaultStrategy;
    std::function<std::int64_t()> clock = now_epoch_ms;
};

class StrategyEngine {
public:
    explicit StrategyEngine(BrokerClient& client, EngineConfig config = {});
    ~StrategyEngine();

    StrategyEngine(const StrategyEngine&) = delete;
    StrategyEngine& operator=(const StrategyEngine&) = delete;

    // Registers a polymorphic Strategy instance prior to initialize() / run().
    [[nodiscard]] Result<void> add_strategy(std::unique_ptr<Strategy> strategy);

    [[nodiscard]] std::size_t strategy_count() const noexcept;
    [[nodiscard]] std::size_t active_strategy_count() const noexcept;
    [[nodiscard]] std::optional<StrategyState> strategy_state(std::string_view strategy_id) const;

    // Step-by-step deterministic lifecycle API (used by run(), tests, and replay harnesses):
    [[nodiscard]] Result<void> initialize();
    void process_event(const BrokerEvent& event);
    void poll_timers();
    void shutdown();

    // Blocking live event loop: subscribes to push events, initializes strategies,
    // dispatches market/order/risk events and periodic timers, recovers across IPC
    // and IB Gateway reconnects, and shuts down cleanly when stop_token is triggered.
    [[nodiscard]] Result<void> run(std::stop_token stop_token);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace strategy
