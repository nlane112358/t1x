"""yfinance OHLCV loader and pandas DataFrame helpers for t1x C++ backtests."""

from __future__ import annotations

import argparse
from pathlib import Path
from typing import Sequence

import pandas as pd

from ._core import (
    AdaptiveTrendStrategy,
    BacktestMetrics,
    BacktestResult,
    BarData,
    BayesianMomentumStrategy,
    KalmanIndicatorStrategy,
    VolatilityManagedReversionStrategy,
)


def bars_per_year_for_interval(interval: str) -> float:
    """Return standard US equity RTH annualization factor for a bar interval."""
    norm = interval.strip().lower()
    mapping = {
        "1m": 252.0 * 390.0,
        "2m": 252.0 * 195.0,
        "5m": 252.0 * 78.0,
        "15m": 252.0 * 26.0,
        "30m": 252.0 * 13.0,
        "60m": 252.0 * 6.5,
        "1h": 252.0 * 6.5,
        "90m": 252.0 * (390.0 / 90.0),
        "1d": 252.0,
        "1wk": 52.0,
        "1mo": 12.0,
    }
    return mapping.get(norm, 252.0)


def dataframe_to_bars(df: pd.DataFrame) -> list[BarData]:
    """Convert an OHLCV pandas DataFrame (from yfinance or CSV) into C++ BarData objects."""
    if df.empty:
        return []

    frame = df.copy()
    if isinstance(frame.columns, pd.MultiIndex):
        frame.columns = frame.columns.get_level_values(0)

    col_map = {str(c).lower(): c for c in frame.columns}
    required = ("open", "high", "low", "close")
    for req in required:
        if req not in col_map:
            raise ValueError(f"DataFrame missing required OHLC column '{req}' (columns={list(frame.columns)})")

    vol_col = col_map.get("volume")
    wap_col = col_map.get("wap") or col_map.get("vwap")

    frame = frame.dropna(subset=[col_map[c] for c in required])

    bars: list[BarData] = []
    for idx, row in frame.iterrows():
        if isinstance(idx, pd.Timestamp):
            ts_str = idx.strftime("%Y-%m-%d %H:%M:%S") if (idx.hour or idx.minute or idx.second) else idx.strftime("%Y-%m-%d")
        else:
            ts_str = str(idx)

        o = float(row[col_map["open"]])
        h = float(row[col_map["high"]])
        l = float(row[col_map["low"]])
        c = float(row[col_map["close"]])
        v = float(row[vol_col]) if vol_col is not None and pd.notna(row[vol_col]) else 0.0
        wap = (
            float(row[wap_col])
            if wap_col is not None and pd.notna(row[wap_col]) and float(row[wap_col]) > 0.0
            else (h + l + c) / 3.0
        )
        bars.append(BarData(time=ts_str, open=o, high=h, low=l, close=c, volume=v, count=0, wap=wap))

    return bars


def fetch_yfinance_bars(
    symbol: str,
    period: str = "5y",
    interval: str = "1d",
    start: str | None = None,
    end: str | None = None,
    auto_adjust: bool = True,
    cache_dir: str | Path | None = None,
    prefer_cache: bool = True,
) -> tuple[list[BarData], pd.DataFrame]:
    """Download historical OHLCV bars via yfinance (with optional local CSV cache) and convert to C++ BarData."""
    cache_path: Path | None = None
    if cache_dir is not None:
        cdir = Path(cache_dir)
        cdir.mkdir(parents=True, exist_ok=True)
        range_tag = f"{start}_{end}" if start else period
        safe_tag = f"{symbol.upper()}_{range_tag}_{interval}_{'adj' if auto_adjust else 'raw'}".replace("/", "-")
        cache_path = cdir / f"{safe_tag}.csv"
        if prefer_cache and cache_path.exists():
            cached_df = pd.read_csv(cache_path, index_col=0, parse_dates=True)
            return dataframe_to_bars(cached_df), cached_df

    import yfinance as yf

    ticker = yf.Ticker(symbol)
    if start is not None:
        df = ticker.history(start=start, end=end, interval=interval, auto_adjust=auto_adjust)
    else:
        df = ticker.history(period=period, interval=interval, auto_adjust=auto_adjust)

    if df.empty:
        if cache_path is not None and cache_path.exists():
            cached_df = pd.read_csv(cache_path, index_col=0, parse_dates=True)
            return dataframe_to_bars(cached_df), cached_df
        raise RuntimeError(f"yfinance returned no data for symbol={symbol} period={period} interval={interval}")

    if cache_path is not None:
        df.to_csv(cache_path)

    return dataframe_to_bars(df), df


def metrics_to_dict(metrics: BacktestMetrics) -> dict[str, float | int]:
    """Convert C++ BacktestMetrics into a Python dictionary."""
    return {
        "initial_equity": metrics.initial_equity,
        "final_equity": metrics.final_equity,
        "total_return_pct": metrics.total_return_pct,
        "buy_and_hold_return_pct": metrics.buy_and_hold_return_pct,
        "annualized_return_pct": metrics.annualized_return_pct,
        "annualized_volatility_pct": metrics.annualized_volatility_pct,
        "sharpe_ratio": metrics.sharpe_ratio,
        "sortino_ratio": metrics.sortino_ratio,
        "max_drawdown_pct": metrics.max_drawdown_pct,
        "calmar_ratio": metrics.calmar_ratio,
        "total_commissions": metrics.total_commissions,
        "turnover": metrics.turnover,
        "total_bars": metrics.total_bars,
        "warmup_bars": metrics.warmup_bars,
        "traded_bars": metrics.traded_bars,
        "total_fills": metrics.total_fills,
    }


def equity_to_dataframe(result: BacktestResult) -> pd.DataFrame:
    """Convert BacktestResult.equity_curve into a time-indexed pandas DataFrame."""
    rows = [
        {
            "time": pt.time,
            "close": pt.close,
            "cash": pt.cash,
            "position": pt.position,
            "market_value": pt.market_value,
            "equity": pt.equity,
            "realized_pnl": pt.realized_pnl,
            "unrealized_pnl": pt.unrealized_pnl,
            "drawdown_pct": pt.drawdown_pct,
        }
        for pt in result.equity_curve
    ]
    df = pd.DataFrame(rows)
    if not df.empty:
        df["time"] = pd.to_datetime(df["time"], utc=True, format="mixed").dt.tz_localize(None)
        df = df.set_index("time")
        first_close = df["close"].iloc[0]
        if first_close > 0:
            df["buy_and_hold_equity"] = result.metrics.initial_equity * (df["close"] / first_close)
    return df


def executions_to_dataframe(result: BacktestResult) -> pd.DataFrame:
    """Convert BacktestResult.executions into a pandas DataFrame."""
    rows = [
        {
            "time": ex.time,
            "exec_id": ex.exec_id,
            "order_id": ex.order_id,
            "client_order_id": ex.client_order_id,
            "symbol": ex.contract.symbol,
            "side": ex.side,
            "shares": ex.shares,
            "price": ex.price,
            "commission": ex.commission,
            "realized_pnl": ex.realized_pnl,
        }
        for ex in result.executions
    ]
    df = pd.DataFrame(rows)
    if not df.empty:
        df["time"] = pd.to_datetime(df["time"], utc=True, format="mixed").dt.tz_localize(None)
    return df


def kalman_history_to_dataframe(
    strategy: KalmanIndicatorStrategy,
    include_warmup: bool = False,
) -> pd.DataFrame:
    """Convert KalmanIndicatorStrategy diagnostic history (weights, uncertainties, signals, z-scores) to DataFrame."""
    feature_names: Sequence[str] = strategy.feature_names()
    ind_names = [n for n in feature_names if n != "intercept"]

    rows = []
    for snap in strategy.history():
        if not include_warmup and snap.is_warmup:
            continue
        row: dict[str, object] = {
            "time": snap.time,
            "close": snap.close,
            "realized_return": snap.realized_return,
            "predicted_return": snap.predicted_return,
            "predicted_std": snap.predicted_std,
            "z_score": snap.z_score,
            "measurement_noise": snap.measurement_noise,
            "target_position": snap.target_position,
            "is_warmup": snap.is_warmup,
        }
        for name, val in zip(ind_names, snap.indicator_values):
            row[f"ind_{name}"] = val
        for name, w, w_std in zip(feature_names, snap.weights, snap.weight_stds):
            row[f"w_{name}"] = w
            row[f"w_std_{name}"] = w_std
        rows.append(row)

    df = pd.DataFrame(rows)
    if not df.empty:
        df["time"] = pd.to_datetime(df["time"], utc=True, format="mixed").dt.tz_localize(None)
        df = df.set_index("time")
    return df


def adaptive_history_to_dataframe(
    strategy: AdaptiveTrendStrategy,
    include_warmup: bool = False,
) -> pd.DataFrame:
    """Convert AdaptiveTrendStrategy diagnostic snapshots to a time-indexed DataFrame."""
    rows = []
    for snap in strategy.history():
        if not include_warmup and snap.is_warmup:
            continue
        rows.append(
            {
                "time": snap.time,
                "close": snap.close,
                "filtered_price": snap.filtered_price,
                "velocity": snap.velocity,
                "velocity_std": snap.velocity_std,
                "trend_score": snap.trend_score,
                "signal": snap.signal,
                "innovation": snap.innovation,
                "innovation_variance": snap.innovation_variance,
                "normalized_innovation": snap.normalized_innovation,
                "norm_innovation_ewma": snap.norm_innovation_ewma,
                "nis_ewma": snap.nis_ewma,
                "process_noise_level": snap.process_noise_level,
                "process_noise_velocity": snap.process_noise_velocity,
                "measurement_noise": snap.measurement_noise,
                "bar_volatility": snap.bar_volatility,
                "annual_volatility": snap.annual_volatility,
                "equity": snap.equity,
                "drawdown": snap.drawdown,
                "effective_drawdown": snap.effective_drawdown,
                "drawdown_multiplier": snap.drawdown_multiplier,
                "vol_scale": snap.vol_scale,
                "target_weight": snap.target_weight,
                "current_weight": snap.current_weight,
                "desired_weight": snap.desired_weight,
                "current_shares": snap.current_shares,
                "target_shares": snap.target_shares,
                "delta_shares": snap.delta_shares,
                "shock_detected": snap.shock_detected,
                "halted": snap.halted,
                "blocked_by_shock": snap.blocked_by_shock,
                "blocked_by_band": snap.blocked_by_band,
                "blocked_by_schedule": snap.blocked_by_schedule,
                "is_emergency_reduction": snap.is_emergency_reduction,
                "traded": snap.traded,
                "is_warmup": snap.is_warmup,
            }
        )

    df = pd.DataFrame(rows)
    if not df.empty:
        df["time"] = pd.to_datetime(df["time"], utc=True, format="mixed").dt.tz_localize(None)
        df = df.set_index("time")
    return df


def bayesian_history_to_dataframe(
    strategy: BayesianMomentumStrategy,
    include_warmup: bool = False,
) -> pd.DataFrame:
    """Convert BayesianMomentumStrategy diagnostic snapshots to a time-indexed DataFrame."""
    rows = []
    for snap in strategy.history():
        if not include_warmup and snap.is_warmup:
            continue
        rows.append(
            {
                "time": snap.time,
                "close": snap.close,
                "log_return": snap.log_return,
                "z_score": snap.z_score,
                "evidence": snap.evidence,
                "conviction": snap.conviction,
                "entropy_bits": snap.entropy_bits,
                "information_gain_bits": snap.information_gain_bits,
                "bar_volatility": snap.bar_volatility,
                "annual_volatility": snap.annual_volatility,
                "vol_scale": snap.vol_scale,
                "target_weight": snap.target_weight,
                "current_weight": snap.current_weight,
                "jsd_bits": snap.jsd_bits,
                "equity": snap.equity,
                "current_shares": snap.current_shares,
                "target_shares": snap.target_shares,
                "delta_shares": snap.delta_shares,
                "is_exit_to_flat": snap.is_exit_to_flat,
                "traded": snap.traded,
                "is_warmup": snap.is_warmup,
            }
        )

    df = pd.DataFrame(rows)
    if not df.empty:
        df["time"] = pd.to_datetime(df["time"], utc=True, format="mixed").dt.tz_localize(None)
        df = df.set_index("time")
    return df


def reversion_history_to_dataframe(
    strategy: VolatilityManagedReversionStrategy,
    include_warmup: bool = False,
) -> pd.DataFrame:
    """Convert VolatilityManagedReversionStrategy snapshots to a time-indexed DataFrame."""
    rows = []
    for snap in strategy.history():
        if not include_warmup and snap.is_warmup:
            continue
        rows.append(
            {
                "time": snap.time,
                "close": snap.close,
                "log_return": snap.log_return,
                "z_score": snap.z_score,
                "fast_evidence": snap.fast_evidence,
                "fast_conviction": snap.fast_conviction,
                "dip_boost": snap.dip_boost,
                "signal": snap.signal,
                "bar_volatility": snap.bar_volatility,
                "annual_volatility": snap.annual_volatility,
                "vol_scale": snap.vol_scale,
                "target_weight": snap.target_weight,
                "current_weight": snap.current_weight,
                "equity": snap.equity,
                "current_shares": snap.current_shares,
                "target_shares": snap.target_shares,
                "delta_shares": snap.delta_shares,
                "traded": snap.traded,
                "is_warmup": snap.is_warmup,
            }
        )

    df = pd.DataFrame(rows)
    if not df.empty:
        df["time"] = pd.to_datetime(df["time"], utc=True, format="mixed").dt.tz_localize(None)
        df = df.set_index("time")
    return df


def _main() -> None:
    parser = argparse.ArgumentParser(description="Download and cache yfinance OHLCV data for backtesting.")
    parser.add_argument("--symbol", default="SPY")
    parser.add_argument("--period", default="5y")
    parser.add_argument("--interval", default="1d")
    parser.add_argument("--cache-dir", default=str(Path(__file__).resolve().parent.parent / "data"))
    parser.add_argument("--refresh", action="store_true")
    args = parser.parse_args()

    bars, df = fetch_yfinance_bars(
        symbol=args.symbol,
        period=args.period,
        interval=args.interval,
        cache_dir=args.cache_dir,
        prefer_cache=not args.refresh,
    )
    print(f"Fetched {len(bars)} {args.interval} bars for {args.symbol} ({df.index[0]} -> {df.index[-1]})")


if __name__ == "__main__":
    _main()
