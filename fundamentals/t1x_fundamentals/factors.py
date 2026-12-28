"""Strictly point-in-time cross-sectional fundamental & momentum factor builder."""

from __future__ import annotations

from bisect import bisect_right
from datetime import date
import math
from typing import Mapping, Sequence

import numpy as np
import pandas as pd

from .db import FundamentalsDB
from .xbrl import compute_pit_snapshot

DEFAULT_WEIGHTS: dict[str, float] = {
    "value_score": 0.25,
    "quality_score": 0.30,
    "growth_score": 0.20,
    "safety_score": 0.10,
    "momentum_score": 0.15,
}


def _safe_ratio(num: object, den: object, *, positive_den: bool = True, clip: tuple[float, float] | None = None) -> float:
    if not isinstance(num, (int, float)) or not isinstance(den, (int, float)):
        return math.nan
    if not math.isfinite(num) or not math.isfinite(den):
        return math.nan
    if positive_den and den <= 0.0:
        return math.nan
    if den == 0.0:
        return math.nan
    val = float(num) / float(den)
    if clip is not None:
        val = max(clip[0], min(clip[1], val))
    return val


def _growth(curr: object, prev: object, *, require_positive_prev: bool = True) -> float:
    if not isinstance(curr, (int, float)) or not isinstance(prev, (int, float)):
        return math.nan
    if not math.isfinite(curr) or not math.isfinite(prev):
        return math.nan
    if require_positive_prev and prev <= 0.0:
        return math.nan
    if abs(prev) <= 1e-12:
        return math.nan
    val = (float(curr) - float(prev)) / abs(float(prev))
    return max(-1.0, min(3.0, val))


def _winsorized_zscore(series: pd.Series, lo_q: float = 0.02, hi_q: float = 0.98) -> pd.Series:
    valid = series.dropna()
    if len(valid) < 3:
        return pd.Series(np.nan, index=series.index)
    lo = valid.quantile(lo_q)
    hi = valid.quantile(hi_q)
    clipped = series.clip(lo, hi)
    std = clipped.std(ddof=0)
    if not np.isfinite(std) or std <= 1e-12:
        return pd.Series(0.0, index=series.index).where(series.notna())
    return (clipped - clipped.mean()) / std


def build_pit_factor_panel(
    db: FundamentalsDB,
    tickers: Sequence[str],
    rebalance_dates: Sequence[str | pd.Timestamp],
    raw_prices: pd.DataFrame,
    adj_prices: pd.DataFrame,
    *,
    splits: pd.DataFrame | None = None,
    max_staleness_days: int = 210,
    weights: Mapping[str, float] | None = None,
) -> pd.DataFrame:
    """Build a strictly point-in-time cross-sectional factor panel indexed by (date, ticker).

    - `raw_prices`: split-UNADJUSTED close prices matching raw SEC share counts.
    - `adj_prices`: split- and dividend-ADJUSTED close prices for 12-1 momentum.
    - `splits`: optional DataFrame of split ratios (e.g. 10.0 for a 10-for-1 split)
      used to adjust raw SEC shares when a split happens between `shares_end_date`
      and the rebalance date.
    """
    ticker_list = [t.strip().upper().replace(".", "-") for t in tickers]
    cik_map = db.ticker_to_cik(ticker_list)
    facts_by_ticker: dict[str, tuple[list, list[str]]] = {}
    for t in ticker_list:
        cik = cik_map.get(t)
        if not cik:
            continue
        facts = db.fetch_facts_for_cik(cik)
        if not facts:
            continue
        # fetch_facts_for_cik already sorts by filed_date ASC
        facts_by_ticker[t] = (facts, [f.filed_date for f in facts])

    snap_cache: dict[tuple[str, int], dict[str, float | str | None]] = {}
    factor_weights = dict(weights) if weights is not None else dict(DEFAULT_WEIGHTS)

    raw_idx = pd.DatetimeIndex(raw_prices.index).normalize()
    adj_idx = pd.DatetimeIndex(adj_prices.index).normalize()
    raw_aligned = raw_prices.copy(); raw_aligned.index = raw_idx
    adj_aligned = adj_prices.copy(); adj_aligned.index = adj_idx
    splits_by_ticker: dict[str, list[tuple[pd.Timestamp, float]]] = {}
    if splits is not None and not splits.empty:
        sp = splits.copy()
        sp.index = pd.DatetimeIndex(sp.index).normalize()
        for col in sp.columns:
            norm_col = str(col).strip().upper().replace(".", "-")
            nz = sp[col].dropna()
            nz = nz[(nz > 0.0) & (nz != 1.0)]
            if not nz.empty:
                splits_by_ticker[norm_col] = [(ts, float(val)) for ts, val in nz.items()]

    all_rows: list[dict[str, object]] = []
    for rb_raw in rebalance_dates:
        rb_ts = pd.Timestamp(rb_raw).normalize()
        rb_str = rb_ts.strftime("%Y-%m-%d")
        rb_date = date.fromisoformat(rb_str)

        pos_raw = raw_idx.searchsorted(rb_ts, side="right") - 1
        pos_adj = adj_idx.searchsorted(rb_ts, side="right") - 1
        if pos_raw < 0 or pos_adj < 0:
            continue

        date_rows: list[dict[str, object]] = []
        for t in ticker_list:
            if t not in facts_by_ticker or t not in raw_aligned.columns or t not in adj_aligned.columns:
                continue
            raw_px = float(raw_aligned[t].iloc[pos_raw])
            if not math.isfinite(raw_px) or raw_px <= 0.0:
                continue

            facts, filed_dates = facts_by_ticker[t]
            cutoff = bisect_right(filed_dates, rb_str)
            if cutoff == 0:
                continue

            cache_key = (t, cutoff)
            snap = snap_cache.get(cache_key)
            if snap is None:
                snap = compute_pit_snapshot(facts[:cutoff], rb_str)
                snap_cache[cache_key] = snap
            if not snap:
                continue

            period_end = snap.get("latest_period_end")
            if isinstance(period_end, str) and period_end:
                if (rb_date - date.fromisoformat(period_end)).days > max_staleness_days:
                    continue

            shares = snap.get("shares_outstanding")
            shares_end = snap.get("shares_outstanding_end_date")
            if not isinstance(shares, (int, float)) or shares <= 0.0:
                shares = snap.get("diluted_shares_ttm")
                shares_end = snap.get("diluted_shares_end_date")
            if not isinstance(shares, (int, float)) or shares <= 0.0:
                continue

            adj_shares = float(shares)
            if isinstance(shares_end, str) and shares_end and t in splits_by_ticker:
                shares_end_ts = pd.Timestamp(shares_end).normalize()
                for split_ts, split_ratio in splits_by_ticker[t]:
                    if shares_end_ts < split_ts <= rb_ts:
                        adj_shares *= split_ratio

            market_cap = raw_px * adj_shares
            debt = snap.get("total_debt") if isinstance(snap.get("total_debt"), (int, float)) else 0.0
            cash = snap.get("cash") if isinstance(snap.get("cash"), (int, float)) else 0.0
            ev = market_cap + float(debt) - float(cash)

            ni = snap.get("net_income_ttm")
            fcf = snap.get("fcf_ttm")
            ebit = snap.get("operating_income_ttm")
            eq = snap.get("equity")
            assets = snap.get("assets")
            gp = snap.get("gross_profit_ttm")
            rev = snap.get("revenue_ttm")
            ocf = snap.get("operating_cash_flow_ttm")

            # Classic 12-1 momentum (skip most recent 21 trading days)
            mom_12_1 = math.nan
            if pos_adj >= 252:
                p_recent = float(adj_aligned[t].iloc[pos_adj - 21])
                p_old = float(adj_aligned[t].iloc[pos_adj - 252])
                if math.isfinite(p_recent) and math.isfinite(p_old) and p_old > 0.0:
                    mom_12_1 = p_recent / p_old - 1.0

            # Also 6-1 momentum fallback for younger listings
            mom_6_1 = math.nan
            if pos_adj >= 126:
                p_recent = float(adj_aligned[t].iloc[pos_adj - 21])
                p_old = float(adj_aligned[t].iloc[pos_adj - 126])
                if math.isfinite(p_recent) and math.isfinite(p_old) and p_old > 0.0:
                    mom_6_1 = p_recent / p_old - 1.0

            accruals = math.nan
            if isinstance(ni, (int, float)) and isinstance(ocf, (int, float)) and isinstance(assets, (int, float)) and assets > 0.0:
                accruals = -(float(ni) - float(ocf)) / float(assets)

            low_lev = -float(debt) / float(assets) if isinstance(assets, (int, float)) and assets > 0.0 else math.nan

            date_rows.append(
                {
                    "date": rb_ts,
                    "ticker": t,
                    "latest_period_end": period_end,
                    "market_cap": market_cap,
                    "earnings_yield": _safe_ratio(ni, market_cap, clip=(-1.0, 0.5)),
                    "fcf_yield": _safe_ratio(fcf, market_cap, clip=(-1.0, 0.5)),
                    "ebit_ev": _safe_ratio(ebit, ev, clip=(-1.0, 0.5)),
                    "book_to_market": _safe_ratio(eq, market_cap, clip=(-0.5, 5.0)),
                    "gross_profitability": _safe_ratio(gp, assets, clip=(-0.5, 2.0)),
                    "roe": _safe_ratio(ni, eq, clip=(-1.0, 2.0)),
                    "roa": _safe_ratio(ni, assets, clip=(-0.5, 1.0)),
                    "op_margin": _safe_ratio(ebit, rev, clip=(-1.0, 1.0)),
                    "low_accruals": max(-1.0, min(1.0, accruals)) if math.isfinite(accruals) else math.nan,
                    "rev_growth": _growth(rev, snap.get("revenue_prev_ttm")),
                    "gp_growth": _growth(gp, snap.get("gross_profit_prev_ttm")),
                    "ni_growth": _growth(ni, snap.get("net_income_prev_ttm")),
                    "low_leverage": max(-2.0, min(0.0, low_lev)) if math.isfinite(low_lev) else math.nan,
                    "mom_12_1": mom_12_1 if math.isfinite(mom_12_1) else mom_6_1,
                }
            )

        if not date_rows:
            continue

        day_df = pd.DataFrame(date_rows)
        # Cross-sectional z-scores strictly within rb_ts
        z_cols: dict[str, pd.Series] = {}
        for col in (
            "earnings_yield",
            "fcf_yield",
            "ebit_ev",
            "book_to_market",
            "gross_profitability",
            "roe",
            "roa",
            "op_margin",
            "low_accruals",
            "rev_growth",
            "gp_growth",
            "ni_growth",
            "low_leverage",
            "mom_12_1",
        ):
            z_cols[col] = _winsorized_zscore(day_df[col])

        day_df["value_score"] = pd.concat([z_cols["earnings_yield"], z_cols["fcf_yield"], z_cols["ebit_ev"], z_cols["book_to_market"]], axis=1).mean(axis=1)
        day_df["quality_score"] = pd.concat([z_cols["gross_profitability"], z_cols["roe"], z_cols["roa"], z_cols["op_margin"], z_cols["low_accruals"]], axis=1).mean(axis=1)
        day_df["growth_score"] = pd.concat([z_cols["rev_growth"], z_cols["gp_growth"], z_cols["ni_growth"]], axis=1).mean(axis=1)
        day_df["safety_score"] = z_cols["low_leverage"]
        day_df["momentum_score"] = z_cols["mom_12_1"]

        # Weighted composite ignoring NaNs per row, re-normalizing across available sleeves.
        w_num = np.zeros(len(day_df), dtype=float)
        w_den = np.zeros(len(day_df), dtype=float)
        for sleeve, weight in factor_weights.items():
            if sleeve not in day_df.columns or weight == 0.0:
                continue
            vals = day_df[sleeve].to_numpy(dtype=float)
            mask = np.isfinite(vals)
            w_num[mask] += weight * vals[mask]
            w_den[mask] += abs(weight)
        day_df["composite_score"] = np.where(w_den > 0.0, w_num / np.maximum(w_den, 1e-12), np.nan)
        all_rows.extend(day_df.to_dict(orient="records"))

    if not all_rows:
        return pd.DataFrame()
    panel = pd.DataFrame(all_rows).set_index(["date", "ticker"]).sort_index()
    return panel
