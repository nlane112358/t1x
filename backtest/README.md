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
