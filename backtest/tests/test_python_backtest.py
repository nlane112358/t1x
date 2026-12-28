from __future__ import annotations

import math
import unittest

import t1x_backtest as tb


def _make_synthetic_bars(n: int = 240) -> list[tb.BarData]:
    bars: list[tb.BarData] = []
    price = 500.0
    for i in range(n):
        drift = 0.0025 if i < (n // 2) else -0.0018
        cycle = 0.004 * math.sin(i * 0.22)
        op = price
        cl = op * math.exp(drift + cycle)
        hi = max(op, cl) * 1.003
        lo = min(op, cl) * 0.997
        year = 2025 + (i // 250)
        day_idx = i % 250
        month = 1 + (day_idx // 22)
        day = 1 + (day_idx % 22)
        ts = f"{year:04d}-{min(month, 12):02d}-{day:02d}"
        bars.append(tb.BarData(time=ts, open=op, high=hi, low=lo, close=cl, volume=100_000 + i * 50))
        price = cl
    return bars


class CustomPyIndicator(tb.Indicator):
    """Pure-Python Indicator subclass plugged into the C++ KalmanIndicatorStrategy."""

    def __init__(self) -> None:
        super().__init__()
        self._prev: float | None = None
        self._val: float | None = None

    def name(self) -> str:
        return "py_one_bar_ret"

    def reset(self) -> None:
        self._prev = None
        self._val = None

    def update(self, bar: tb.BarData) -> float | None:
        if self._prev is None:
            self._prev = bar.close
            return None
        ret = (bar.close - self._prev) / self._prev
        self._prev = bar.close
        self._val = max(-3.0, min(3.0, ret * 100.0))
        return self._val

    def value(self) -> float | None:
        return self._val


class CustomPyStrategy(tb.Strategy):
    """Pure-Python Strategy subclass executed inside the C++23 StrategyEngine."""

    def __init__(self, symbol: str = "SPY") -> None:
        super().__init__()
        self.contract = tb.ContractSpec.stock(symbol)
        self.bars_seen = 0
        self.fills_seen = 0

    def id(self) -> str:
        return "py-custom-strat"

    def subscriptions(self) -> tb.SubscriptionPlan:
        return tb.SubscriptionPlan(
            contracts=[self.contract],
            bars=[tb.BarSubscription(self.contract, duration="30 D", bar_size="1 day")],
        )

    def on_bar(self, ctx: tb.StrategyContext, event: tb.BarEvent) -> None:
        self.bars_seen += 1
        pos = ctx.net_position(self.contract)
        if self.bars_seen == 5 and pos == 0.0:
            order = tb.OrderBuilder.buy(self.contract, 20.0).market().build()
            ctx.submit_order(order)
        elif self.bars_seen == 25 and pos > 0.0:
            order = tb.OrderBuilder.sell(self.contract, pos).market().build()
            ctx.submit_order(order)

    def on_execution(self, ctx: tb.StrategyContext, execution: tb.ExecutionRecord) -> None:
        self.fills_seen += 1


class PythonBindingsBacktestTests(unittest.TestCase):
    def test_cpp_kalman_strategy_and_dataframe_exports(self) -> None:
        self.assertIn("kalman_indicator", tb.registered_strategies())
        self.assertIn("sma_crossover", tb.registered_strategies())

        bars = _make_synthetic_bars(240)
        strat = tb.KalmanIndicatorStrategy(
            {
                "id": "kalman-spy",
                "symbol": "SPY",
                "process_noise": 1e-5,
                "initial_variance": 1e-3,
                "entry_z": 0.25,
                "exit_z": 0.08,
                "full_size_z": 1.2,
                "max_position_qty": 100.0,
                "min_rebalance_qty": 10.0,
                "allow_short": True,
                "order_type": "MKT",
            }
        )

        cfg = tb.BacktestConfig()
        cfg.initial_cash = 100_000.0
        cfg.warmup_bars = 50
        cfg.bars_per_year = 252.0

        result = tb.run_backtest(strat, tb.ContractSpec.stock("SPY"), bars, cfg)
        self.assertEqual(result.metrics.traded_bars, 190)
        self.assertGreater(result.metrics.total_fills, 0)

        eq_df = tb.equity_to_dataframe(result)
        self.assertEqual(len(eq_df), 190)
        self.assertIn("buy_and_hold_equity", eq_df.columns)

        kf_df = tb.kalman_history_to_dataframe(strat, include_warmup=False)
        self.assertEqual(len(kf_df), 190)
        self.assertIn("w_ema_trend", kf_df.columns)
        self.assertIn("w_bollinger_rev", kf_df.columns)

    def test_python_indicator_inside_cpp_kalman_strategy(self) -> None:
        bars = _make_synthetic_bars(120)
        py_ind = CustomPyIndicator()
        cpp_ind = tb.RsiIndicator(14, "rsi_14")

        strat = tb.KalmanIndicatorStrategy(
            {"id": "hybrid-kalman", "symbol": "SPY", "entry_z": 0.3, "exit_z": 0.1},
            indicators=[py_ind, cpp_ind],
        )
        self.assertEqual(strat.feature_names(), ["intercept", "py_one_bar_ret", "rsi_14"])

        cfg = tb.BacktestConfig()
        cfg.warmup_bars = 30
        res = tb.run_backtest(strat, tb.ContractSpec.stock("SPY"), bars, cfg)
        self.assertEqual(res.metrics.traded_bars, 90)
        self.assertEqual(len(strat.weights()), 3)

    def test_pure_python_strategy_subclass_in_cpp_engine(self) -> None:
        bars = _make_synthetic_bars(100)
        py_strat = CustomPyStrategy("SPY")

        cfg = tb.BacktestConfig()
        cfg.warmup_bars = 20
        res = tb.run_backtest(py_strat, tb.ContractSpec.stock("SPY"), bars, cfg)

        self.assertEqual(py_strat.bars_seen, 80)
        self.assertEqual(py_strat.fills_seen, 2)
        self.assertEqual(res.metrics.total_fills, 2)

    def test_adaptive_trend_strategy_and_diagnostics(self) -> None:
        self.assertIn("adaptive_trend", tb.registered_strategies())
        bars = _make_synthetic_bars(240)
        strat = tb.AdaptiveTrendStrategy(
            {
                "id": "adaptive-spy",
                "symbol": "SPY",
                "trend_decay": 0.99,
                "level_process_noise": 1.0,
                "velocity_process_noise": 1e-4,
                "measurement_noise_scale": 0.05,
                "signal_scale": 0.35,
                "target_volatility": 0.12,
                "max_drawdown": 0.10,
                "rebalance_band": 0.03,
                "rebalance_every_bars": 5,
            }
        )
        cfg = tb.BacktestConfig()
        cfg.initial_cash = 100_000.0
        cfg.warmup_bars = 50
        cfg.bars_per_year = 252.0

        res = tb.run_backtest(strat, tb.ContractSpec.stock("SPY"), bars, cfg)
        self.assertEqual(res.metrics.traded_bars, 190)
        self.assertGreater(res.metrics.total_fills, 0)

        diag_df = tb.adaptive_history_to_dataframe(strat, include_warmup=False)
        self.assertEqual(len(diag_df), 190)
        for col in ("filtered_price", "velocity", "trend_score", "normalized_innovation", "nis_ewma", "target_weight"):
            self.assertIn(col, diag_df.columns)

        # Direct allocator sanity check
        alloc = tb.Allocator()
        self.assertAlmostEqual(alloc.evaluate_signal(0.95, 0.10, 0.05).target_weight, 0.2375, places=9)

        # Multi-speed ensemble and GaussianCdf mapping check
        ens = tb.MultiSpeedKalmanEnsemble()
        lp = 5.0
        for _ in range(40):
            lp += 0.001
            est = ens.update(lp, 1e-4)
        self.assertTrue(est.ready)
        self.assertGreater(est.fast.velocity, est.slow.velocity)
        mu_h, var_h = ens.forecast_horizon(10.0)
        self.assertGreater(mu_h, 0.0)
        self.assertGreater(var_h, 0.0)

        cdf_cfg = tb.AllocationConfig()
        cdf_cfg.signal_mapping = tb.SignalMapping.GaussianCdf
        cdf_cfg.use_volatility_targeting = False
        cdf_cfg.use_drawdown_scaling = False
        cdf_alloc = tb.Allocator(cdf_cfg)
        self.assertAlmostEqual(cdf_alloc.evaluate_score(0.0, 0.15, 0.0).signal, 0.50, places=12)


if __name__ == "__main__":
    unittest.main()
