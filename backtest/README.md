# t1x Backtesting & Python Bindings

Python `pybind11` bindings for the C++23 `strategy/` library (`t1x_backtest`)
paired with a zero-lookahead C++ historical simulation engine and `yfinance`
data loader.

## Quickstart

```sh
make venv
make test
make notebook
```

## Capabilities

- **Zero-rewrite C++ strategy parity**: Backtest compiled C++23 strategies
  (`KalmanIndicatorStrategy`, `SmaCrossoverStrategy`, or any strategy registered
  in `StrategyRegistry`) directly from Python/Jupyter at native C++ speed.
- **Polymorphic Python subclassing**: Subclass `t1x_backtest.Strategy` or
  `t1x_backtest.Indicator` directly in Python and run them inside the C++23
  `StrategyEngine` and `KalmanIndicatorStrategy`.
- **Zero-lookahead execution model**: Orders submitted at bar $t$ close execute
  against bar $t+1$'s OHLC path (`MKT`, `LMT`, `STP`, `STP LMT`, and parent/child
  OCA brackets) with configurable adverse slippage and IBKR per-share
  commissions (`$0.005/share`, `$1.00` minimum).
- **`SPY` Kalman Filter Notebook**: See
  [kalman_spy_backtest.ipynb](kalman_spy_backtest.ipynb) for an end-to-end
  walk-forward backtest of `KalmanIndicatorStrategy` on real `SPY` `yfinance`
  bars, visualizing dynamic indicator weight trajectories $\mathbf{w}_t \pm \sigma_t$,
  predictive confidence $z$-scores, and equity/drawdown performance against
  `SPY` Buy & Hold and `SmaCrossoverStrategy`.

## Architecture

```mermaid
flowchart LR
    YF["yfinance or CSV Cache"] --> Data["t1x_backtest.data (fetch_yfinance_bars / dataframe_to_bars)"]
    Data -->|"BarData list"| Core["pybind11 (_core)"]

    subgraph Engine["C++23 Backtest Runtime"]
        RB["run_backtest()"] --> SE["StrategyEngine (stream_bars_are_final = true)"]
        SE <--> BB["BacktestBrokerClient"]
        SE --> Strat["C++23 Strategies (Kalman, SMA, AdaptiveTrend, BayesianMomentum)"]
        SE --> PyStrat["Python Subclasses (Strategy / Indicator)"]
    end

    Core --> RB
    RB --> Res["BacktestResult (metrics, equity_curve, executions, orders)"]
    Res --> DF["pandas DataFrames (equity_to_dataframe / executions_to_dataframe / metrics_to_dict)"]
```

### Zero-Lookahead Bar Loop

```mermaid
sequenceDiagram
    participant Py as Python / Notebook
    participant RB as run_backtest()
    participant BB as BacktestBrokerClient
    participant SE as StrategyEngine
    participant S as Strategy

    Py->>RB: bars, contract, BacktestConfig
    RB->>BB: warmup_slice = bars[0..warmup-1]
    RB->>SE: initialize()
    SE->>BB: fetch_bars() warmup
    BB-->>SE: warmup_slice
    SE->>S: on_warmup_bars(warmup_slice)
    SE->>S: on_start(ctx)

    loop For each bar[i], i = warmup..N-1
        RB->>BB: on_next_bar(bar[i])
        Note over BB: Fill prior working orders against bar[i] OHLC with slippage and commission
        BB-->>RB: order, execution, commission, position events
        RB->>SE: process_event(fill_events)
        SE->>S: on_order_status / on_execution / on_commission / on_position
        RB->>SE: process_event(BarEvent bar[i], closed=true)
        SE->>S: on_bar(ctx, event)
        S-->>BB: submit_order() queued for bar[i+1]
        opt i == N-1 and flatten_on_finish
            RB->>BB: flatten_at_close(bar[i])
            BB-->>SE: flatten fill events
        end
        RB->>BB: record_equity_point(bar[i])
    end

    RB->>SE: shutdown()
    SE->>S: on_stop(ctx)
    RB-->>Py: BacktestResult
```
