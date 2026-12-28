"""Fetch historical raw (split-unadjusted), adjusted close, and split ratios via yfinance."""

from __future__ import annotations

import argparse
from pathlib import Path
import time

import numpy as np
import pandas as pd
import yfinance as yf


def normalize_index(df: pd.DataFrame) -> pd.DataFrame:
    out = df.copy()
    raw_idx = pd.to_datetime(out.index)
    if getattr(raw_idx, "tz", None) is not None:
        # yfinance Ticker.history() emits local NY midnight (-05:00/-04:00);
        # yfinance.download() emits naive NY exchange dates.
        raw_idx = raw_idx.tz_convert("America/New_York").tz_localize(None)
    out.index = raw_idx.normalize()
    return out[~out.index.duplicated(keep="last")].sort_index()


def reconstruct_raw_close(split_adj_close: pd.Series, splits: pd.Series) -> pd.Series:
    """Undo yfinance split adjustment: raw_t = close_t * prod_{s > t} split_ratio[s]."""
    sp = splits.reindex(split_adj_close.index).fillna(1.0).astype(float)
    sp = sp.where(sp > 0.0, 1.0)
    # Product of splits strictly AFTER date t
    cum_from_end = sp.iloc[::-1].cumprod().iloc[::-1]
    cum_after = cum_from_end.shift(-1).fillna(1.0)
    return split_adj_close * cum_after


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--tickers-file", default="fundamentals/data/universe.txt")
    parser.add_argument("--out-dir", default="fundamentals/data")
    parser.add_argument("--start", default="2012-01-01")
    parser.add_argument("--batch-size", type=int, default=50)
    args = parser.parse_args()

    out_dir = Path(args.out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)

    tickers = [
        line.strip().upper().replace(".", "-")
        for line in Path(args.tickers_file).read_text(encoding="utf-8").splitlines()
        if line.strip() and not line.strip().startswith("#")
    ]
    print(f"Downloading {len(tickers)} tickers from {args.start} in batches of {args.batch_size}...")

    raw_cols: dict[str, pd.Series] = {}
    adj_cols: dict[str, pd.Series] = {}
    split_cols: dict[str, pd.Series] = {}
    failed: list[str] = []

    for i in range(0, len(tickers), args.batch_size):
        batch = tickers[i : i + args.batch_size]
        df = yf.download(
            batch,
            start=args.start,
            auto_adjust=False,
            actions=True,
            group_by="ticker",
            threads=True,
            progress=False,
        )
        if df is None or df.empty:
            failed.extend(batch)
            continue

        for t in batch:
            try:
                sub = df[t] if isinstance(df.columns, pd.MultiIndex) and t in df.columns.get_level_values(0) else (df if len(batch) == 1 else None)
                if sub is None or sub.empty or "Close" not in sub.columns or "Adj Close" not in sub.columns:
                    failed.append(t)
                    continue
                close_s = sub["Close"].dropna()
                adj_s = sub["Adj Close"].dropna()
                if close_s.empty or adj_s.empty:
                    failed.append(t)
                    continue
                sp_s = sub["Stock Splits"] if "Stock Splits" in sub.columns else pd.Series(0.0, index=sub.index)
                raw_s = reconstruct_raw_close(close_s, sp_s)
                raw_cols[t] = raw_s
                adj_cols[t] = adj_s
                nz = sp_s.dropna()
                nz = nz[(nz > 0.0) & (nz != 1.0)]
                if not nz.empty:
                    split_cols[t] = nz
            except Exception as exc:
                print(f"  WARN {t}: {exc}")
                failed.append(t)

        print(f"  batch {i // args.batch_size + 1}: ok={len(raw_cols)} failed={len(failed)}")
        time.sleep(0.3)

    raw_df = normalize_index(pd.DataFrame(raw_cols))
    adj_df = normalize_index(pd.DataFrame(adj_cols))
    splits_df = normalize_index(pd.DataFrame(split_cols)) if split_cols else pd.DataFrame(index=raw_df.index)

    # Also grab SPY + ^IRX freshly aligned? Keep existing backtest/data CSVs as fallback, write SPY too.
    spy = yf.download("SPY", start=args.start, auto_adjust=False, actions=False, progress=False)
    if spy is not None and not spy.empty:
        if isinstance(spy.columns, pd.MultiIndex):
            spy_adj = spy["Adj Close"].iloc[:, 0]
        else:
            spy_adj = spy["Adj Close"]
        spy_df = normalize_index(spy_adj.to_frame("SPY"))
        spy_df.to_csv(out_dir / "spy_adj.csv")

    raw_df.to_csv(out_dir / "raw_prices.csv")
    adj_df.to_csv(out_dir / "adj_prices.csv")
    splits_df.to_csv(out_dir / "splits.csv")

    print(
        f"Saved raw_prices={raw_df.shape}, adj_prices={adj_df.shape}, splits={splits_df.shape}, "
        f"date_range=({raw_df.index.min().date()} -> {raw_df.index.max().date()}), failed={len(failed)}"
    )
    if failed:
        print("Failed tickers:", ",".join(failed[:30]))

    # Quick split-factor sanity check for NVDA / AAPL
    for sym in ("NVDA", "AAPL"):
        if sym in raw_df.columns and sym in splits_df.columns:
            sp_dates = splits_df[sym].dropna()
            for dt, ratio in sp_dates.items():
                pos = raw_df.index.searchsorted(dt)
                if 1 <= pos < len(raw_df):
                    prev_px = raw_df[sym].iloc[pos - 1]
                    curr_px = raw_df[sym].iloc[pos]
                    if np.isfinite(prev_px) and np.isfinite(curr_px):
                        print(f"  split check {sym} {dt.date()} ({ratio}x): prev_raw={prev_px:.2f} -> curr_raw={curr_px:.2f}")


if __name__ == "__main__":
    main()
