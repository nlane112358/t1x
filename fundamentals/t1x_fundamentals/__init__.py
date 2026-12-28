"""Point-in-time SEC EDGAR fundamentals ingestion, factor engine, and backtester."""

from .backtest import CrossSectionalBacktestResult, run_long_only_picker
from .config import Settings
from .db import FundamentalsDB, RawFactRow
from .factors import DEFAULT_WEIGHTS, build_pit_factor_panel
from .ingest import (
    ingest_bulk_zip,
    ingest_companyfacts_payload,
    poll_latest_filings,
    sync_company_tickers,
    sync_universe,
)
from .sec_client import FilingEntry, SecEdgarClient, parse_edgar_atom_feed
from .xbrl import compute_pit_snapshot, derive_standalone_quarters, normalize_cik, parse_companyfacts_json

__all__ = [
    "CrossSectionalBacktestResult",
    "DEFAULT_WEIGHTS",
    "FilingEntry",
    "FundamentalsDB",
    "RawFactRow",
    "SecEdgarClient",
    "Settings",
    "build_pit_factor_panel",
    "compute_pit_snapshot",
    "derive_standalone_quarters",
    "ingest_bulk_zip",
    "ingest_companyfacts_payload",
    "normalize_cik",
    "parse_companyfacts_json",
    "parse_edgar_atom_feed",
    "poll_latest_filings",
    "run_long_only_picker",
    "sync_company_tickers",
    "sync_universe",
]
