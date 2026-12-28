# t1x Fundamentals (SEC EDGAR Point-in-Time Pipeline & Stock Picker)

Reads raw SEC EDGAR filings (nightly bulk `companyfacts.zip` streaming ingest
plus real-time/end-of-day Atom feed polling for `10-K`/`10-Q`/`8-K`), stores
them point-in-time by `filed_date` in SQLite, computes causal cross-sectional
fundamental factors, and backtests long-only stock-picking portfolios.

## Quickstart

1. Copy `.env.example` to `.env` and set a real `SEC_USER_AGENT` (required by
   SEC EDGAR fair-access policy):

   ```sh
   cp .env.example .env
   ```

2. Ingest fundamentals:
   - **Full bulk archive** (streams `companyfacts.zip` without extracting ~15 GB):
     ```sh
     make bulk
     ```
   - **Targeted ticker universe** (fast per-CIK `companyfacts` JSON with ETags):
     ```sh
     PYTHONPATH=. ../backtest/.venv/bin/python -m t1x_fundamentals sync-universe --tickers-file tickers.txt
     ```
   - **End-of-day / intraday incremental polling** (refreshes only CIKs with newly filed reports):
     ```sh
     make poll
     make watch   # continuous polling loop
     ```

3. Run offline tests:

   ```sh
   make test
   ```

## Point-in-Time Guarantees

- Every XBRL fact in `raw_facts` keeps its exact SEC `filed_date`, `form`, and `accession`.
- `compute_pit_snapshot(facts, as_of_date)` filters strictly `filed_date <= as_of_date`.
- Standalone quarterly flow values differenced from YTD `10-Q`/`10-K` spans receive `filed_date = max(filed_full, filed_prev_ytd)`.
- Historical market cap multiplies **raw split-unadjusted price** by **raw SEC share count** so stock splits cancel identically; total returns and 12–1 momentum use split- and dividend-adjusted closes.
