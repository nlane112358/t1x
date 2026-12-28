"""Zero-lookahead cross-sectional long-only portfolio backtester."""

from __future__ import annotations

from dataclasses import dataclass
import numpy as np
import pandas as pd


@dataclass(frozen=True)
class CrossSectionalBacktestResult:
    equity_curve: pd.Series
    returns: pd.Series
    weights: pd.DataFrame
    holdings_log: list[dict[str, object]]
    metrics: dict[str, float]


def run_long_only_picker(
    panel: pd.DataFrame,
    adj_prices: pd.DataFrame,
    *,
    score_col: str = "composite_score",
    top_n: int = 20,
    weighting: str = "equal",
    cost_bps: float = 5.0,
    min_names: int = 5,
    max_single_weight: float = 0.15,
    benchmark_prices: pd.Series | None = None,
    rf_daily: pd.Series | None = None,
) -> CrossSectionalBacktestResult:
    """Simulate a strictly causal long-only top-N cross-sectional portfolio.

    Signals observed at the close of rebalance date `t` fill at close of `t`
    (with turnover transaction cost deducted) and earn returns starting on `t+1`.
    """
    if panel.empty:
        raise ValueError("factor panel is empty")

    prices = adj_prices.copy()
    prices.index = pd.DatetimeIndex(prices.index).normalize()
    daily_rets = prices.pct_change().fillna(0.0)
    rb_dates = sorted(panel.index.get_level_values("date").unique())

    equity = 1.0
    actual_w = pd.Series(0.0, index=prices.columns, dtype=float)
    total_turnover = 0.0
    eq_rows: list[tuple[pd.Timestamp, float]] = []
    w_rows: list[tuple[pd.Timestamp, dict[str, float]]] = []
    holdings_log: list[dict[str, object]] = []

    rb_set_idx = 0
    started = False
    for idx_pos, dt in enumerate(daily_rets.index):
        if started:
            day_r = daily_rets.iloc[idx_pos]
            port_ret = float((actual_w * day_r).sum())
            equity *= 1.0 + port_ret
            actual_w = actual_w * (1.0 + day_r) / max(1.0 + port_ret, 1e-12)
            eq_rows.append((dt, equity))
            w_rows.append((dt, actual_w[actual_w > 1e-6].to_dict()))

        if rb_set_idx < len(rb_dates) and dt >= rb_dates[rb_set_idx]:
            rb_dt = rb_dates[rb_set_idx]
            rb_set_idx += 1
            cross = panel.loc[rb_dt].dropna(subset=[score_col]).sort_values(score_col, ascending=False)
            cross = cross[cross.index.isin(prices.columns)]
            if len(cross) < min_names:
                continue

            selected = cross.head(top_n)
            target_w = pd.Series(0.0, index=prices.columns, dtype=float)
            if weighting == "equal":
                w_val = min(1.0 / len(selected), max_single_weight)
                target_w.loc[selected.index] = w_val
                if target_w.sum() > 0.0:
                    target_w /= target_w.sum()
            elif weighting == "score":
                # Softmax-like positive score tilt capped at max_single_weight
                s = selected[score_col]
                s_pos = (s - s.min()) + 0.25
                w = s_pos / s_pos.sum()
                w = w.clip(upper=max_single_weight)
                w = w / w.sum()
                target_w.loc[selected.index] = w
            elif weighting == "rank":
                ranks = pd.Series(np.arange(len(selected), 0, -1, dtype=float), index=selected.index)
                w = (ranks / ranks.sum()).clip(upper=max_single_weight)
                target_w.loc[selected.index] = w / w.sum()
            else:
                raise ValueError(f"unknown weighting '{weighting}' (expected 'equal', 'score', or 'rank')")

            turnover = float((target_w - actual_w).abs().sum())
            cost = turnover * (cost_bps / 10_000.0)
            if started:
                equity *= 1.0 - cost
                if eq_rows:
                    eq_rows[-1] = (eq_rows[-1][0], equity)
            else:
                equity *= 1.0 - cost
                eq_rows.append((dt, equity))
                w_rows.append((dt, target_w[target_w > 1e-6].to_dict()))
                started = True

            actual_w = target_w
            total_turnover += turnover
            holdings_log.append(
                {
                    "date": rb_dt,
                    "n_candidates": int(len(cross)),
                    "tickers": list(selected.index),
                    "turnover": turnover,
                }
            )

    eq_s = pd.Series([v for _, v in eq_rows], index=[d for d, _ in eq_rows], name="equity")
    eq_s = eq_s / eq_s.iloc[0]
    rets = eq_s.pct_change().dropna()
    years = max(len(rets) / 252.0, 1e-9)
    cagr = (eq_s.iloc[-1] ** (1.0 / years) - 1.0) * 100.0
    vol = float(rets.std() * np.sqrt(252.0) * 100.0)
    sharpe = float((rets.mean() / rets.std()) * np.sqrt(252.0)) if rets.std() > 0 else 0.0
    down = rets[rets < 0]
    sortino = float((rets.mean() / down.std()) * np.sqrt(252.0)) if len(down) > 1 and down.std() > 0 else 0.0
    max_dd = float((eq_s / eq_s.cummax() - 1.0).min() * 100.0)

    ex_sr = float("nan")
    if rf_daily is not None:
        rf = rf_daily.reindex(rets.index).ffill().fillna(0.0)
        ex = rets - rf
        if ex.std() > 0:
            ex_sr = float((ex.mean() / ex.std()) * np.sqrt(252.0))

    metrics: dict[str, float] = {
        "total_return_pct": float((eq_s.iloc[-1] - 1.0) * 100.0),
        "cagr_pct": float(cagr),
        "vol_pct": vol,
        "sharpe": sharpe,
        "excess_sharpe": ex_sr,
        "sortino": sortino,
        "max_dd_pct": max_dd,
        "calmar": float(cagr / abs(max_dd)) if max_dd < 0 else float("nan"),
        "annual_turnover": float(total_turnover / years),
        "rebalances": float(len(holdings_log)),
    }

    if benchmark_prices is not None:
        bp = benchmark_prices.copy()
        bp.index = pd.DatetimeIndex(bp.index).normalize()
        br = bp.reindex(eq_s.index).ffill().pct_change().dropna()
        aligned = rets.reindex(br.index).dropna()
        br = br.reindex(aligned.index)
        active = aligned - br
        if active.std() > 0:
            metrics["info_ratio"] = float((active.mean() / active.std()) * np.sqrt(252.0))
        b_cagr = float(((1.0 + br).prod() ** (252.0 / len(br)) - 1.0) * 100.0) if len(br) > 0 else float("nan")
        metrics["alpha_cagr_pct"] = float(cagr - b_cagr)

    w_df = pd.DataFrame([w for _, w in w_rows], index=[d for d, _ in w_rows]).fillna(0.0)
    return CrossSectionalBacktestResult(
        equity_curve=eq_s,
        returns=rets,
        weights=w_df,
        holdings_log=holdings_log,
        metrics=metrics,
    )
