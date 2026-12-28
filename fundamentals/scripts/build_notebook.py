"""Generate fundamentals/fundamental_stock_picker.ipynb cleanly (nbformat v4.5 with explicit cell IDs)."""

from __future__ import annotations

import json
from pathlib import Path
from typing import Any


def md(cell_id: str, source: str) -> dict[str, Any]:
    return {
        "cell_type": "markdown",
        "id": cell_id,
        "metadata": {},
        "source": [line + "\n" for line in source.splitlines()][:-1]
        + ([source.splitlines()[-1]] if source.splitlines() else []),
    }


def code(cell_id: str, source: str) -> dict[str, Any]:
    lines = source.splitlines()
    return {
        "cell_type": "code",
        "id": cell_id,
        "execution_count": None,
        "metadata": {},
        "outputs": [],
        "source": [line + "\n" for line in lines[:-1]] + ([lines[-1]] if lines else []),
    }


CELLS: list[dict[str, Any]] = [
    md(
        "intro-md",
        """# SEC EDGAR Point-in-Time Fundamental Stock Picker

This notebook evaluates strictly **point-in-time (PIT)**, long-only cross-sectional equity strategies built directly from raw SEC EDGAR XBRL filings (`10-K`, `10-Q`, `10-K/A`, `10-Q/A`) ingested into [fundamentals.db](data/fundamentals.db) via the `t1x_fundamentals` pipeline (`bulk companyfacts.zip` streaming + incremental Atom-feed polling).

> **Important Biases & Caveats (Read Before Interpreting Returns)**
> 1. **Survivorship Bias (MAJOR)**: The universe is a *current* S&P 500 constituent list (503 tickers across all 11 GICS sectors). Companies that were delisted, bankrupt, acquired, or removed from the index between 2012 and 2026 are missing. Removing winners added *after* they rallied (`Date added <= rebalance_date` check in Section 6) reduces hindsight-addition bias, but **cannot** restore removed/failed companies. Real-world out-of-sample returns will be materially lower than any backtest on a current constituent list.
> 2. **Execution Timing & Costs**: Signals computed from close prices and filings strictly with `filed_date <= rebalance_date` fill at that close (paying turnover costs) and earn returns starting on `t+1`. Section 6 adds a **+1 trading day fill delay** check and **0–50 bps** turnover cost stress test.
> 3. **Concentration, Taxes & Tracking Error**: Top-10 to Top-20 portfolios carry significant idiosyncratic risk, drawdowns, sector tilts (e.g., Technology/Growth), and taxable short-term capital gains when rebalanced monthly.
> 4. **Research Only**: Nothing here is investment advice or a claim of guaranteed future outperformance.""",
    ),
    code(
        "imports-setup",
        """import sys
import time
from pathlib import Path

import matplotlib.pyplot as plt
import numpy as np
import pandas as pd

ROOT = Path.cwd()
if not (ROOT / "t1x_fundamentals").exists():
    ROOT = ROOT / "fundamentals"
sys.path.insert(0, str(ROOT))

from t1x_fundamentals import (
    FundamentalsDB,
    build_pit_factor_panel,
    compute_pit_snapshot,
    run_long_only_picker,
)

DATA_DIR = ROOT / "data"
BACKTEST_DATA_DIR = ROOT.parent / "backtest" / "data"
plt.rcParams.update({"figure.figsize": (12, 5.5), "axes.grid": True, "grid.alpha": 0.25})
pd.set_option("display.max_columns", 25)
pd.set_option("display.width", 140)
print("ROOT:", ROOT)""",
    ),
    md(
        "sec1-md",
        """## 1. Pipeline Status, Price Alignment & PIT Integrity Verification

We load the SQLite PIT fundamentals store, split-unadjusted `raw_prices.csv` (matching pre-split SEC share counts), dividend- & split-adjusted `adj_prices.csv` (for total returns and 12–1 momentum), `splits.csv` (to bridge splits occurring *between* the SEC cover-page share date and a rebalance date), `spy_adj.csv`, and `^IRX` (13-week Treasury yield for Excess Sharpe).""",
    ),
    code(
        "sec1-load",
        """db = FundamentalsDB(DATA_DIR / "fundamentals.db")
print("DB status:", db.status_summary())

constituents = pd.read_csv(DATA_DIR / "sp500_constituents.csv")
constituents["ticker"] = (
    constituents["Symbol"].astype(str).str.strip().str.upper().str.replace(".", "-", regex=False)
)
constituents["date_added"] = pd.to_datetime(constituents["Date added"], errors="coerce")
sector_map = constituents.set_index("ticker")["GICS Sector"].to_dict()
added_map = constituents.set_index("ticker")["date_added"].to_dict()

# Deduplicate dual-class shares sharing the same CIK (keep tickers present in DB companies table)
db_cmap = db.ticker_to_cik(constituents["ticker"].tolist())
tickers = sorted(t for t in constituents["ticker"].unique() if t in db_cmap)
print(f"Constituents: {len(constituents)} | Mapped unique CIK tickers in DB: {len(tickers)}")

raw_prices = pd.read_csv(DATA_DIR / "raw_prices.csv", index_col=0, parse_dates=True).sort_index()
adj_prices = pd.read_csv(DATA_DIR / "adj_prices.csv", index_col=0, parse_dates=True).sort_index()
splits_df = pd.read_csv(DATA_DIR / "splits.csv", index_col=0, parse_dates=True).sort_index()
spy_adj = pd.read_csv(DATA_DIR / "spy_adj.csv", index_col=0, parse_dates=True)["SPY"].sort_index()

irx_raw = pd.read_csv(BACKTEST_DATA_DIR / "^IRX_max_1d_adj.csv", index_col=0)
irx_idx = pd.to_datetime(irx_raw.index, utc=True).tz_convert("America/New_York").tz_localize(None).normalize()
irx_raw.index = irx_idx
rf_daily = (irx_raw["Close"].astype(float) / 100.0) / 252.0
rf_daily = rf_daily[~rf_daily.index.duplicated(keep="last")].sort_index()

print(
    f"Prices: {raw_prices.shape[0]} days x {raw_prices.shape[1]} tickers "
    f"({raw_prices.index.min().date()} -> {raw_prices.index.max().date()})"
)
print(f"SPY range: {spy_adj.index.min().date()} -> {spy_adj.index.max().date()}")""",
    ),
    code(
        "sec1-checks",
        """# 1) Strict PIT filed_date check on Apple (day before vs day of FY2024 10-K filing)
aapl_cik = db_cmap.get("AAPL")
aapl_facts = db.fetch_facts_for_cik(aapl_cik)
k_filings = sorted(
    {(f.filed_date, f.end_date) for f in aapl_facts if f.form == "10-K" and f.metric == "revenue"},
    reverse=True,
)
latest_filed, latest_end = k_filings[0]
day_before = (pd.Timestamp(latest_filed) - pd.Timedelta(days=1)).strftime("%Y-%m-%d")
snap_before = compute_pit_snapshot(aapl_facts, day_before)
snap_on = compute_pit_snapshot(aapl_facts, latest_filed)
print(f"AAPL 10-K filed {latest_filed} (period end {latest_end}):")
print(f"  As of {day_before}: latest_period_end={snap_before.get('latest_period_end')}, rev_ttm=${(snap_before.get('revenue_ttm') or 0)/1e9:.2f}B, ni_ttm=${(snap_before.get('net_income_ttm') or 0)/1e9:.2f}B")
print(f"  As of {latest_filed}: latest_period_end={snap_on.get('latest_period_end')}, rev_ttm=${(snap_on.get('revenue_ttm') or 0)/1e9:.2f}B, ni_ttm=${(snap_on.get('net_income_ttm') or 0)/1e9:.2f}B")

# 2) Historical split-invariance market-cap check around NVDA 2024-06-10 (10:1) & AAPL 2020-08-31 (4:1)
def check_mcap(sym: str, dt_list: list[str]) -> pd.DataFrame:
    cik = db_cmap[sym]
    facts = db.fetch_facts_for_cik(cik)
    rows = []
    for ds in dt_list:
        ts = pd.Timestamp(ds)
        pos = raw_prices.index.searchsorted(ts, side="right") - 1
        px_date = raw_prices.index[pos]
        px = float(raw_prices[sym].iloc[pos])
        snap = compute_pit_snapshot(facts, ds)
        sh = float(snap["shares_outstanding"])
        sh_end = pd.Timestamp(snap["shares_outstanding_end_date"])
        adj_sh = sh
        if sym in splits_df.columns:
            for sp_ts, ratio in splits_df[sym].dropna().items():
                if sh_end < sp_ts <= ts:
                    adj_sh *= float(ratio)
        rows.append(
            {
                "ticker": sym,
                "date": px_date.date(),
                "raw_px": round(px, 2),
                "sec_shares_B": round(sh / 1e9, 3),
                "split_adj_shares_B": round(adj_sh / 1e9, 3),
                "market_cap_T": round(px * adj_sh / 1e12, 3),
            }
        )
    return pd.DataFrame(rows)

print("\\nSplit-invariance market cap check:")
display_df = pd.concat([
    check_mcap("NVDA", ["2024-05-31", "2024-06-07", "2024-06-10", "2024-06-28"]),
    check_mcap("AAPL", ["2020-08-28", "2020-08-31", "2020-09-30"]),
    check_mcap("AMZN", ["2022-06-03", "2022-06-06", "2022-06-30"]),
], ignore_index=True)
print(display_df.to_string(index=False))""",
    ),
    md(
        "sec2-md",
        """## 2. Build Monthly PIT Cross-Sectional Factor Panel (`2014–2026`)

We rebalance on the **actual last trading day of each month** from January 2014 through November 2026 (allowing at least 2012–2013 for 12–1 momentum and YoY growth history). Each cross-section computes 2%/98% winsorized z-scores *strictly within that date* for:
- **Value (`value_score`)**: Earnings Yield, FCF Yield, EBIT/EV, Book-to-Market
- **Quality (`quality_score`)**: Gross Profitability (`GP/Assets`, Novy-Marx), ROE, ROA, Operating Margin, Low Accruals (`-(NI - OCF)/Assets`)
- **Growth (`growth_score`)**: YoY TTM Revenue, Gross Profit, and Net Income growth
- **Safety (`safety_score`)**: Low Leverage (`-Total Debt / Assets`)
- **Momentum (`momentum_score`)**: Classic 12–1 total-return momentum (skipping the latest 21 trading days)""",
    ),
    code(
        "sec2-panel",
        """# Actual last trading day of each month in 2014-01 .. 2026-11
month_ends = adj_prices.groupby(adj_prices.index.to_period("M")).tail(1).index
rb_dates = [d for d in month_ends if pd.Timestamp("2014-01-01") <= d <= pd.Timestamp("2026-11-30")]

panel_cache = DATA_DIR / "factor_panel.csv"
t0 = time.monotonic()
if panel_cache.exists():
    panel = pd.read_csv(panel_cache, parse_dates=["date", "date_added"]).set_index(["date", "ticker"]).sort_index()
    print(f"Loaded cached PIT panel: {panel.shape} in {time.monotonic() - t0:.1f}s")
else:
    panel = build_pit_factor_panel(
        db,
        tickers,
        rb_dates,
        raw_prices,
        adj_prices,
        splits=splits_df,
        max_staleness_days=210,
    )
    panel["sector"] = panel.index.get_level_values("ticker").map(sector_map).fillna("Unknown")
    panel["date_added"] = panel.index.get_level_values("ticker").map(added_map)
    panel.reset_index().to_csv(panel_cache, index=False)
    print(f"Built & cached PIT panel: {panel.shape} across {len(rb_dates)} months in {time.monotonic() - t0:.1f}s")

cov = panel.groupby(level="date").size()
print(f"Stocks per month: min={cov.min()}, median={int(cov.median())}, max={cov.max()}")

sleeves = ["value_score", "quality_score", "growth_score", "safety_score", "momentum_score", "composite_score"]
print("\\nNon-null coverage (% of panel rows):")
print((panel[sleeves].notna().mean() * 100.0).round(1).to_string())""",
    ),
    md(
        "sec3-md",
        """## 3. Factor Diagnostics: Rank IC & Quintile Spreads

Before testing portfolios, we measure each sleeve's standalone **Spearman Rank IC** against next-month forward total returns (`t` close → `t+1` month-end close) across:
- **Full**: `2014–2026`
- **In-Sample (IS)**: `2014–2019`
- **Out-of-Sample (OOS)**: `2020–2026`""",
    ),
    code(
        "sec3-ic-quintiles",
        """# Compute strictly causal next-month forward total return per (date, ticker)
rb_px = adj_prices.reindex(rb_dates)
fwd_ret_1m = rb_px.shift(-1) / rb_px - 1.0
fwd_stack = fwd_ret_1m.stack().rename("fwd_1m")
fwd_stack.index.names = ["date", "ticker"]
panel_eval = panel.join(fwd_stack, how="left").dropna(subset=["fwd_1m"])

is_end = pd.Timestamp("2019-12-31")
diag_rows = []
quintile_ann = {}
for col in sleeves:
    sub = panel_eval.dropna(subset=[col, "fwd_1m"])
    ic_by_dt = sub.groupby(level="date").apply(lambda g: g[col].rank().corr(g["fwd_1m"].rank()) if len(g) >= 20 else np.nan).dropna()
    ic_is = ic_by_dt[ic_by_dt.index <= is_end]
    ic_oos = ic_by_dt[ic_by_dt.index > is_end]

    def stats(s: pd.Series) -> tuple[float, float, float]:
        if len(s) < 3 or s.std() == 0:
            return np.nan, np.nan, np.nan
        return float(s.mean()), float(s.mean() / s.std() * np.sqrt(12)), float(s.mean() / (s.std() / np.sqrt(len(s))))

    m_f, ir_f, t_f = stats(ic_by_dt)
    m_i, _, _ = stats(ic_is)
    m_o, _, _ = stats(ic_oos)

    # Quintile annualized returns (Q1 bottom -> Q5 top)
    q_rets = {q: [] for q in range(1, 6)}
    for dt, g in sub.groupby(level="date"):
        if len(g) < 50:
            continue
        bins = pd.qcut(g[col].rank(method="first"), 5, labels=[1, 2, 3, 4, 5])
        for q in range(1, 6):
            q_rets[q].append(float(g.loc[bins == q, "fwd_1m"].mean()))
    q_ann = {f"Q{q}": ((np.prod([1.0 + r for r in q_rets[q]]) ** (12.0 / len(q_rets[q]))) - 1.0) * 100.0 for q in range(1, 6)}
    quintile_ann[col] = q_ann

    diag_rows.append(
        {
            "factor": col,
            "IC_full": round(m_f, 4),
            "IC_IS": round(m_i, 4),
            "IC_OOS": round(m_o, 4),
            "ICIR_ann": round(ir_f, 2),
            "t_stat": round(t_f, 2),
            "Q1_%": round(q_ann["Q1"], 1),
            "Q5_%": round(q_ann["Q5"], 1),
            "Q5-Q1_%": round(q_ann["Q5"] - q_ann["Q1"], 1),
        }
    )

ic_table = pd.DataFrame(diag_rows).set_index("factor")
print(ic_table.to_string())

fig, axes = plt.subplots(2, 3, figsize=(14, 7.5), sharey=True)
for ax, col in zip(axes.flat, sleeves):
    vals = [quintile_ann[col][f"Q{q}"] for q in range(1, 6)]
    colors = ["#c0392b", "#e67e22", "#95a5a6", "#2980b9", "#27ae60"]
    ax.bar([f"Q{q}" for q in range(1, 6)], vals, color=colors)
    ax.set_title(f"{col} (Q5-Q1={vals[-1]-vals[0]:+.1f}%/yr)")
    ax.set_ylabel("Ann. Return (%)")
    ax.axhline(0, color="black", lw=0.8)
fig.suptitle("Annualized Quintile Returns by PIT Factor Sleeve (2014–2026, gross of costs)", fontsize=13)
fig.tight_layout()
plt.show()""",
    ),
    md(
        "sec4-md",
        """## 4. Helper Metrics & Single-Factor Long-Only Sleeves vs Benchmarks

Every strategy is compared on the **exact same daily return calendar** against:
- **SPY Buy & Hold** (S&P 500 ETF total return)
- **EW Universe** (equal-weight monthly rebalanced across the eligible PIT S&P 500 universe — separates *stock-picking alpha* from *small-cap/equal-weight tilt & survivorship bias*)""",
    ),
    code(
        "sec4-single",
        """def summarize_equity(eq: pd.Series, spy_s: pd.Series, rf_s: pd.Series, label: str, turnover: float = 0.0) -> dict[str, float]:
    eq = eq.dropna()
    eq = eq / eq.iloc[0]
    r = eq.pct_change().dropna()
    years = max(len(r) / 252.0, 1e-9)
    total = (eq.iloc[-1] - 1.0) * 100.0
    cagr = (eq.iloc[-1] ** (1.0 / years) - 1.0) * 100.0
    vol = float(r.std() * np.sqrt(252.0) * 100.0)
    sr = float((r.mean() / r.std()) * np.sqrt(252.0)) if r.std() > 0 else np.nan
    rf = rf_s.reindex(r.index).ffill().fillna(0.0)
    ex = r - rf
    ex_sr = float((ex.mean() / ex.std()) * np.sqrt(252.0)) if ex.std() > 0 else np.nan
    dd = float((eq / eq.cummax() - 1.0).min() * 100.0)
    calmar = float(cagr / abs(dd)) if dd < 0 else np.nan
    spy_eq = spy_s.reindex(eq.index).ffill()
    spy_r = spy_eq.pct_change().dropna()
    al_r = r.reindex(spy_r.index).dropna()
    spy_r = spy_r.reindex(al_r.index)
    act = al_r - spy_r
    ir = float((act.mean() / act.std()) * np.sqrt(252.0)) if act.std() > 0 else np.nan
    spy_cagr = float((spy_eq.iloc[-1] / spy_eq.iloc[0]) ** (1.0 / years) - 1.0) * 100.0
    return {
        "strategy": label,
        "total_%": round(total, 1),
        "CAGR_%": round(cagr, 2),
        "vol_%": round(vol, 2),
        "Sharpe": round(sr, 2),
        "ExSR": round(ex_sr, 2),
        "maxDD_%": round(dd, 1),
        "Calmar": round(calmar, 2),
        "turn/yr": round(turnover, 2),
        "IR_vs_SPY": round(ir, 2),
        "CAGR-SPY_%": round(cagr - spy_cagr, 2),
    }

def slice_metrics(res_eq: pd.Series, label: str, turnover: float = 0.0) -> dict[str, object]:
    full = summarize_equity(res_eq, spy_adj, rf_daily, label, turnover)
    is_eq = res_eq[res_eq.index <= is_end]
    oos_eq = res_eq[res_eq.index > is_end]
    m_is = summarize_equity(is_eq, spy_adj, rf_daily, label)
    m_oos = summarize_equity(oos_eq, spy_adj, rf_daily, label)
    full["IS_CAGR_%"] = m_is["CAGR_%"]
    full["IS_ExSR"] = m_is["ExSR"]
    full["OOS_CAGR_%"] = m_oos["CAGR_%"]
    full["OOS_ExSR"] = m_oos["ExSR"]
    return full

COST_BPS = 5.0
ew_res = run_long_only_picker(panel, adj_prices, score_col="composite_score", top_n=600, weighting="equal", cost_bps=COST_BPS, benchmark_prices=spy_adj, rf_daily=rf_daily)
spy_eq_full = spy_adj.reindex(ew_res.equity_curve.index).ffill()

single_rows = [
    slice_metrics(spy_eq_full, "SPY Buy & Hold", 0.0),
    slice_metrics(ew_res.equity_curve, "EW Universe (PIT)", ew_res.metrics["annual_turnover"]),
]
single_curves = {"SPY Buy & Hold": spy_eq_full / spy_eq_full.iloc[0], "EW Universe": ew_res.equity_curve}

for col in sleeves:
    res = run_long_only_picker(panel, adj_prices, score_col=col, top_n=25, weighting="equal", max_single_weight=0.10, cost_bps=COST_BPS, benchmark_prices=spy_adj, rf_daily=rf_daily)
    lbl = f"{col.replace('_score', '').title()} Top-25"
    single_rows.append(slice_metrics(res.equity_curve, lbl, res.metrics["annual_turnover"]))
    single_curves[lbl] = res.equity_curve

single_df = pd.DataFrame(single_rows).set_index("strategy")
print(single_df.to_string())""",
    ),
    md(
        "sec5-md",
        """## 5. Multi-Factor Long-Only Stock Pickers & Ablations

We evaluate classic literature multi-factor presets (without peeking at OOS to fit weights) plus concentration (`top_n`), weighting (`equal`, `rank`, `score`), **sector-neutralized** scoring, and **quarterly vs monthly** rebalancing:
- **Balanced** (default `t1x_fundamentals`): `25% Value / 30% Quality / 20% Growth / 10% Safety / 15% Momentum`
- **QGM (Quality-Growth-Momentum)**: `40% Quality / 30% Growth / 30% Momentum`
- **VQM (Value-Quality-Momentum)**: `35% Value / 35% Quality / 30% Momentum`
- **GARP-Mom**: `15% Value / 35% Quality / 25% Growth / 5% Safety / 20% Momentum`
- **Balanced Sector-Neutral**: z-score each sleeve *within* each GICS sector before combining (tests whether alpha survives removing pure Tech overweight).""",
    ),
    code(
        "sec5-multifactor",
        """def add_composite(df: pd.DataFrame, weights: dict[str, float], name: str, sector_neutral: bool = False) -> pd.Series:
    if not sector_neutral:
        num = np.zeros(len(df), dtype=float)
        den = np.zeros(len(df), dtype=float)
        for col, w in weights.items():
            vals = df[col].to_numpy(dtype=float)
            m = np.isfinite(vals)
            num[m] += w * vals[m]
            den[m] += abs(w)
        return pd.Series(np.where(den > 0, num / np.maximum(den, 1e-12), np.nan), index=df.index, name=name)

    def z_within(s: pd.Series) -> pd.Series:
        std = s.std(ddof=0)
        if len(s.dropna()) < 5 or not np.isfinite(std) or std <= 1e-12:
            return pd.Series(np.nan, index=s.index)
        return (s - s.mean()) / std

    sn_cols = {}
    for col in weights:
        sn_cols[col] = df.groupby([df.index.get_level_values("date"), df["sector"]])[col].transform(z_within)
    sn_df = pd.DataFrame(sn_cols, index=df.index)
    return add_composite(sn_df, weights, name, sector_neutral=False)

W_BAL = {"value_score": 0.25, "quality_score": 0.30, "growth_score": 0.20, "safety_score": 0.10, "momentum_score": 0.15}
W_QGM = {"quality_score": 0.40, "growth_score": 0.30, "momentum_score": 0.30}
W_VQM = {"value_score": 0.35, "quality_score": 0.35, "momentum_score": 0.30}
W_GARP = {"value_score": 0.15, "quality_score": 0.35, "growth_score": 0.25, "safety_score": 0.05, "momentum_score": 0.20}

panel["bal_score"] = panel["composite_score"]
panel["qgm_score"] = add_composite(panel, W_QGM, "qgm_score")
panel["vqm_score"] = add_composite(panel, W_VQM, "vqm_score")
panel["garp_score"] = add_composite(panel, W_GARP, "garp_score")
panel["bal_sn_score"] = add_composite(panel, W_BAL, "bal_sn_score", sector_neutral=True)
panel["qgm_sn_score"] = add_composite(panel, W_QGM, "qgm_sn_score", sector_neutral=True)

q_dates = rb_dates[::3]
panel_q = panel.loc[panel.index.get_level_values("date").isin(q_dates)]

configs = [
    ("Balanced Top-10 (Eq)", panel, "bal_score", 10, "equal", 0.15),
    ("Balanced Top-20 (Eq)", panel, "bal_score", 20, "equal", 0.10),
    ("Balanced Top-20 (Rank)", panel, "bal_score", 20, "rank", 0.12),
    ("Balanced Top-20 (Score)", panel, "bal_score", 20, "score", 0.12),
    ("Balanced Top-30 (Eq)", panel, "bal_score", 30, "equal", 0.10),
    ("Balanced Top-20 Qtrly", panel_q, "bal_score", 20, "equal", 0.10),
    ("Balanced SN Top-20 (Eq)", panel, "bal_sn_score", 20, "equal", 0.10),
    ("VQM Top-20 (Eq)", panel, "vqm_score", 20, "equal", 0.10),
    ("GARP-Mom Top-20 (Eq)", panel, "garp_score", 20, "equal", 0.10),
    ("QGM Top-10 (Eq)", panel, "qgm_score", 10, "equal", 0.15),
    ("QGM Top-15 (Eq)", panel, "qgm_score", 15, "equal", 0.12),
    ("QGM Top-20 (Eq)", panel, "qgm_score", 20, "equal", 0.10),
    ("QGM Top-20 Qtrly", panel_q, "qgm_score", 20, "equal", 0.10),
    ("QGM SN Top-20 (Eq)", panel, "qgm_sn_score", 20, "equal", 0.10),
]

mf_rows = [
    slice_metrics(spy_eq_full, "SPY Buy & Hold", 0.0),
    slice_metrics(ew_res.equity_curve, "EW Universe (PIT)", ew_res.metrics["annual_turnover"]),
]
mf_results = {}
for lbl, pnl, col, n, wt, cap in configs:
    res = run_long_only_picker(pnl, adj_prices, score_col=col, top_n=n, weighting=wt, max_single_weight=cap, cost_bps=COST_BPS, benchmark_prices=spy_adj, rf_daily=rf_daily)
    mf_results[lbl] = res
    mf_rows.append(slice_metrics(res.equity_curve, lbl, res.metrics["annual_turnover"]))

mf_df = pd.DataFrame(mf_rows).set_index("strategy")
print(mf_df.to_string())""",
    ),
    code(
        "sec5-plots",
        """fig, (ax1, ax2) = plt.subplots(2, 1, figsize=(13, 8.5), sharex=True, gridspec_kw={"height_ratios": [2.2, 1.0]})

plot_items = [
    ("SPY Buy & Hold", spy_eq_full / spy_eq_full.iloc[0], "black", 2.0, "-"),
    ("EW Universe", ew_res.equity_curve, "#7f8c8d", 1.5, "--"),
    ("Balanced Top-20 (Eq)", mf_results["Balanced Top-20 (Eq)"].equity_curve, "#2980b9", 1.8, "-"),
    ("VQM Top-20 (Eq)", mf_results["VQM Top-20 (Eq)"].equity_curve, "#8e44ad", 1.6, "-"),
    ("GARP-Mom Top-20 (Eq)", mf_results["GARP-Mom Top-20 (Eq)"].equity_curve, "#e67e22", 1.7, "-"),
    ("QGM Top-20 (Eq)", mf_results["QGM Top-20 (Eq)"].equity_curve, "#27ae60", 2.0, "-"),
    ("QGM SN Top-20 (Eq)", mf_results["QGM SN Top-20 (Eq)"].equity_curve, "#16a085", 1.5, ":"),
    ("QGM Top-10 (Eq)", mf_results["QGM Top-10 (Eq)"].equity_curve, "#c0392b", 1.5, "-."),
]

for lbl, eq, color, lw, ls in plot_items:
    ax1.plot(eq.index, eq.values, label=f"{lbl} ({(eq.iloc[-1]-1)*100:,.0f}%)", color=color, lw=lw, ls=ls)
    dd = (eq / eq.cummax() - 1.0) * 100.0
    ax2.plot(dd.index, dd.values, color=color, lw=1.2, ls=ls, label=lbl)

ax1.axvline(is_end, color="gray", ls=":", lw=1.3)
ax1.text(is_end, ax1.get_ylim()[0] * 1.15, "  IS | OOS Split (2020-01)", color="gray", fontsize=9)
ax1.set_yscale("log")
ax1.set_title("Cross-Sectional PIT Fundamental Stock Pickers vs SPY & EW Universe (Log Growth of $1, 5 bps cost)")
ax1.set_ylabel("Portfolio Value ($1 start, log)")
ax1.legend(loc="upper left", fontsize=8.5, ncol=2)

ax2.axvline(is_end, color="gray", ls=":", lw=1.3)
ax2.set_ylabel("Drawdown (%)")
ax2.set_xlabel("Date")
fig.tight_layout()
plt.show()""",
    ),
    md(
        "sec6-md",
        """## 6. Robustness Checks: Survivorship Check, Cost Stress, +1-Day Delay & Sector Exposure

1. **Hindsight-Addition Check (`Date added <= rebalance_date`)**: Excludes stocks added to the S&P 500 *after* each rebalance date. Remember: this reduces addition hindsight bias, but **cannot** restore companies removed/delisted since 2014.
2. **Transaction Cost Stress (`0, 5, 10, 25, 50 bps`)** per dollar traded.
3. **+1 Trading Day Fill Delay**: Shifts rebalance execution forward 1 trading day to ensure results do not depend on rebalance-close price snaps.
4. **Calendar-Year Returns & Sector Weights** over time.""",
    ),
    code(
        "sec6-robustness",
        """# 1) Date added <= rebalance_date check
rb_col = panel.index.get_level_values("date")
mask_added = panel["date_added"].isna() | (panel["date_added"] <= rb_col)
panel_pit_member = panel.loc[mask_added]

ew_pm = run_long_only_picker(panel_pit_member, adj_prices, score_col="bal_score", top_n=600, weighting="equal", cost_bps=COST_BPS, benchmark_prices=spy_adj, rf_daily=rf_daily)
bal_pm = run_long_only_picker(panel_pit_member, adj_prices, score_col="bal_score", top_n=20, weighting="equal", max_single_weight=0.10, cost_bps=COST_BPS, benchmark_prices=spy_adj, rf_daily=rf_daily)
qgm_pm = run_long_only_picker(panel_pit_member, adj_prices, score_col="qgm_score", top_n=20, weighting="equal", max_single_weight=0.10, cost_bps=COST_BPS, benchmark_prices=spy_adj, rf_daily=rf_daily)
qgm_sn_pm = run_long_only_picker(panel_pit_member, adj_prices, score_col="qgm_sn_score", top_n=20, weighting="equal", max_single_weight=0.10, cost_bps=COST_BPS, benchmark_prices=spy_adj, rf_daily=rf_daily)

pm_df = pd.DataFrame([
    slice_metrics(spy_eq_full, "SPY Buy & Hold", 0.0),
    slice_metrics(ew_res.equity_curve, "EW All Current (503)", ew_res.metrics["annual_turnover"]),
    slice_metrics(ew_pm.equity_curve, "EW DateAdded<=t", ew_pm.metrics["annual_turnover"]),
    slice_metrics(mf_results["Balanced Top-20 (Eq)"].equity_curve, "Balanced-20 Current", mf_results["Balanced Top-20 (Eq)"].metrics["annual_turnover"]),
    slice_metrics(bal_pm.equity_curve, "Balanced-20 DateAdded<=t", bal_pm.metrics["annual_turnover"]),
    slice_metrics(mf_results["QGM Top-20 (Eq)"].equity_curve, "QGM-20 Current", mf_results["QGM Top-20 (Eq)"].metrics["annual_turnover"]),
    slice_metrics(qgm_pm.equity_curve, "QGM-20 DateAdded<=t", qgm_pm.metrics["annual_turnover"]),
    slice_metrics(qgm_sn_pm.equity_curve, "QGM-SN-20 DateAdded<=t", qgm_sn_pm.metrics["annual_turnover"]),
]).set_index("strategy")
print("=== Hindsight-Addition Check (Date added <= rebalance date) ===")
print(pm_df.to_string())

# 2) Cost stress
cost_rows = []
for bps in (0.0, 5.0, 10.0, 25.0, 50.0):
    r_bal = run_long_only_picker(panel_pit_member, adj_prices, score_col="bal_score", top_n=20, weighting="equal", max_single_weight=0.10, cost_bps=bps, rf_daily=rf_daily)
    r_qgm = run_long_only_picker(panel_pit_member, adj_prices, score_col="qgm_score", top_n=20, weighting="equal", max_single_weight=0.10, cost_bps=bps, rf_daily=rf_daily)
    cost_rows.append({
        "cost_bps": bps,
        "Bal20_DA_CAGR_%": round(r_bal.metrics["cagr_pct"], 2),
        "Bal20_DA_ExSR": round(r_bal.metrics["excess_sharpe"], 2),
        "QGM20_DA_CAGR_%": round(r_qgm.metrics["cagr_pct"], 2),
        "QGM20_DA_ExSR": round(r_qgm.metrics["excess_sharpe"], 2),
    })
print("\\n=== Transaction Cost Stress (DateAdded<=t) ===")
print(pd.DataFrame(cost_rows).to_string(index=False))

# 3) +1 trading day execution delay
idx_pos = adj_prices.index.searchsorted(rb_dates)
delayed_map = {rb_dates[i]: adj_prices.index[min(p + 1, len(adj_prices.index) - 1)] for i, p in enumerate(idx_pos)}
panel_d1 = panel_pit_member.copy()
panel_d1.index = pd.MultiIndex.from_arrays(
    [panel_d1.index.get_level_values("date").map(delayed_map), panel_d1.index.get_level_values("ticker")],
    names=["date", "ticker"],
)
qgm_d1 = run_long_only_picker(panel_d1, adj_prices, score_col="qgm_score", top_n=20, weighting="equal", max_single_weight=0.10, cost_bps=COST_BPS, rf_daily=rf_daily)
print("\\n=== +1 Trading Day Execution Delay (QGM-20 DateAdded<=t) ===")
print(pd.DataFrame([
    summarize_equity(qgm_pm.equity_curve, spy_adj, rf_daily, "Close t fill", qgm_pm.metrics["annual_turnover"]),
    summarize_equity(qgm_d1.equity_curve, spy_adj, rf_daily, "Close t+1 fill", qgm_d1.metrics["annual_turnover"]),
]).set_index("strategy").to_string())""",
    ),
    code(
        "sec6-calendar-sector",
        """# Calendar-year returns
eq_comp = pd.DataFrame({
    "SPY": spy_eq_full,
    "EW_DA": ew_pm.equity_curve,
    "Bal20_DA": bal_pm.equity_curve,
    "QGM20_DA": qgm_pm.equity_curve,
    "QGM_SN20_DA": qgm_sn_pm.equity_curve,
}).dropna()
ye = eq_comp.resample("YE").last()
cal_rets = ye.pct_change() * 100.0
cal_rets.iloc[0] = (ye.iloc[0] / eq_comp.iloc[0] - 1.0) * 100.0
cal_rets.index = cal_rets.index.year
cal_rets["QGM-SPY"] = cal_rets["QGM20_DA"] - cal_rets["SPY"]
print("=== Calendar-Year Returns (%, 5 bps cost, DateAdded<=t) ===")
print(cal_rets.round(1).to_string())

# Average GICS sector weights over time for QGM-20 DateAdded<=t
w_qgm = qgm_pm.weights
sec_cols = {}
for col in w_qgm.columns:
    sec = sector_map.get(col, "Unknown")
    sec_cols[sec] = sec_cols.get(sec, 0.0) + w_qgm[col]
sec_df = pd.DataFrame(sec_cols).resample("ME").mean() * 100.0

fig, ax = plt.subplots(figsize=(13, 4.8))
sec_df.plot.area(ax=ax, colormap="tab20", alpha=0.85, linewidth=0.3)
ax.set_title("QGM Top-20 (DateAdded<=t) Average GICS Sector Allocation Over Time")
ax.set_ylabel("Weight (%)")
ax.set_ylim(0, 100)
ax.legend(loc="center left", bbox_to_anchor=(1.01, 0.5), fontsize=8)
fig.tight_layout()
plt.show()

print("\\nMean GICS Sector Weights (%) over full sample:")
print(sec_df.mean().sort_values(ascending=False).round(1).to_string())""",
    ),
    md(
        "sec7-md",
        """## 7. Latest Live Top-20 Snapshot (Informational Only) & Conclusions

The table below lists the latest rebalance date's top-20 ranked names under the **QGM (Quality-Growth-Momentum)** and **Balanced** composites using strictly ingested SEC EDGAR filings. This is displayed for pipeline inspection and **is not investment advice**.""",
    ),
    code(
        "sec7-snapshot",
        """latest_dt = panel_pit_member.index.get_level_values("date").max()
snap = panel_pit_member.loc[latest_dt].copy()
cols_show = [
    "sector", "latest_period_end", "market_cap", "fcf_yield", "gross_profitability",
    "roe", "rev_growth", "mom_12_1", "value_score", "quality_score", "growth_score", "momentum_score", "qgm_score", "bal_score"
]
top_qgm = snap.dropna(subset=["qgm_score"]).sort_values("qgm_score", ascending=False).head(20)[cols_show].copy()
top_qgm["mktcap_$B"] = (top_qgm.pop("market_cap") / 1e9).round(1)
for pct_col in ("fcf_yield", "gross_profitability", "roe", "rev_growth", "mom_12_1"):
    top_qgm[pct_col] = (top_qgm[pct_col] * 100.0).round(1)
for z_col in ("value_score", "quality_score", "growth_score", "momentum_score", "qgm_score", "bal_score"):
    top_qgm[z_col] = top_qgm[z_col].round(2)

print(f"Latest rebalance snapshot date: {latest_dt.date()} (QGM Top-20, informational only)")
print(top_qgm.to_string())
db.close()""",
    ),
    md(
        "sec7-conclusions",
        """### Key Takeaways & Next Steps

*(Summary numbers should be interpreted strictly alongside the executed outputs above.)*

- **Zero-lookahead PIT architecture**: Every XBRL fact is keyed by SEC `filed_date`, YTD flows are differenced into standalone quarters only once both cumulative filings are public, and historical `market_cap = raw_price × split_adjusted_sec_shares` removes stock-split distortions.
- **What drove returns vs `SPY`**: Quality, Growth, and 12–1 Momentum delivered the strongest spreads across 2014–2026; check the **Sector-Neutral (`SN`)** rows and the **DateAdded<=t** table in Section 6 to see how much headline outperformance reflects genuine cross-sectional selection vs Technology/Growth tilt and survivorship bias.
- **Honest survivorship warning**: Even after filtering `Date added <= rebalance_date`, delisted/bankrupt/removed S&P 500 stocks are absent from any free current constituent CSV. Live production validation requires a paid PIT constituent feed (e.g., CRSP/Compustat/Sharadar) and forward paper trading.
- **Running live ingestion daily**:
  - `make -C fundamentals bulk` — nightly bulk `companyfacts.zip` streaming ingest.
  - `make -C fundamentals poll` — end-of-day incremental Atom feed poll (`10-K`/`10-Q`/`8-K`).
  - `make -C fundamentals watch` — continuous polling loop refreshing changed CIKs as soon as filings hit EDGAR.""",
    ),
]


def main() -> None:
    nb = {
        "cells": CELLS,
        "metadata": {
            "kernelspec": {
                "display_name": "Python 3",
                "language": "python",
                "name": "python3",
            },
            "language_info": {
                "name": "python",
                "version": "3.15",
            },
        },
        "nbformat": 4,
        "nbformat_minor": 5,
    }
    out = Path(__file__).resolve().parents[1] / "fundamental_stock_picker.ipynb"
    out.write_text(json.dumps(nb, indent=2) + "\n", encoding="utf-8")
    print(f"Wrote {out} ({len(CELLS)} cells)")


if __name__ == "__main__":
    main()
