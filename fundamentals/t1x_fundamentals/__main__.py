"""CLI for bulk SEC EDGAR ingestion and real-time/end-of-day filing polling."""

from __future__ import annotations

import argparse
import json
import logging
from pathlib import Path
import time

from .config import Settings
from .db import FundamentalsDB
from .ingest import ingest_bulk_zip, poll_latest_filings, sync_company_tickers, sync_universe
from .sec_client import SecEdgarClient


def _read_tickers(path: str) -> list[str]:
    text = Path(path).read_text(encoding="utf-8")
    return [line.strip() for line in text.replace(",", "\n").splitlines() if line.strip() and not line.strip().startswith("#")]


def main() -> None:
    logging.basicConfig(level=logging.INFO, format="%(asctime)s %(levelname)s %(name)s: %(message)s")
    parser = argparse.ArgumentParser(description="t1x SEC EDGAR point-in-time fundamentals CLI")
    parser.add_argument("--db", default=None, help="Path to SQLite DB (default: FUNDAMENTALS_DB_PATH)")
    parser.add_argument("--user-agent", default=None, help="SEC User-Agent (default: SEC_USER_AGENT)")

    sub = parser.add_subparsers(dest="command", required=True)

    sub.add_parser("status", help="Print DB row counts and latest filing dates")

    p_bulk = sub.add_parser("ingest-bulk", help="Download (or read local) bulk companyfacts.zip")
    p_bulk.add_argument("--zip-path", default=None, help="Existing local companyfacts.zip path")
    p_bulk.add_argument("--tickers-file", default=None, help="Optional filter file of tickers to ingest")
    p_bulk.add_argument("--max-companies", type=int, default=None, help="Limit companies ingested")

    p_sync = sub.add_parser("sync-universe", help="Fetch per-CIK CompanyFacts JSON for a ticker list")
    p_sync.add_argument("--tickers-file", required=True, help="File containing tickers")
    p_sync.add_argument("--cache-dir", default="data/cache", help="Optional cache dir for CIK JSON")

    p_poll = sub.add_parser("poll-latest", help="Poll EDGAR Atom feed for newly filed reports")
    p_poll.add_argument("--count", type=int, default=100, help="Entries per form to fetch")
    p_poll.add_argument("--tickers-file", default=None, help="Optional universe ticker filter")

    p_watch = sub.add_parser("watch", help="Continuously poll EDGAR for newly filed reports")
    p_watch.add_argument("--interval", type=float, default=None, help="Seconds between polls")
    p_watch.add_argument("--tickers-file", default=None, help="Optional universe ticker filter")

    args = parser.parse_args()
    settings = Settings.from_env(user_agent=args.user_agent, db_path=args.db)
    db = FundamentalsDB(settings.db_path)

    try:
        if args.command == "status":
            print(json.dumps(db.status_summary(), indent=2))
            return

        client = SecEdgarClient(settings)

        if args.command == "ingest-bulk":
            zip_path = Path(args.zip_path) if args.zip_path else settings.data_dir / "companyfacts.zip"
            if not zip_path.exists():
                logging.info("downloading bulk archive to %s", zip_path)
                client.download_bulk_companyfacts(zip_path)
            ciks = None
            if args.tickers_file:
                tickers = _read_tickers(args.tickers_file)
                cmap = db.ticker_to_cik(tickers)
                if len(cmap) < len(tickers):
                    sync_company_tickers(client, db)
                    cmap = db.ticker_to_cik(tickers)
                ciks = set(cmap.values())
            print(json.dumps(ingest_bulk_zip(db, zip_path, ciks=ciks, max_companies=args.max_companies), indent=2))
            return

        if args.command == "sync-universe":
            tickers = _read_tickers(args.tickers_file)
            print(json.dumps(sync_universe(client, db, tickers, cache_dir=args.cache_dir), indent=2))
            return

        universe_ciks = None
        if getattr(args, "tickers_file", None):
            tickers = _read_tickers(args.tickers_file)
            cmap = db.ticker_to_cik(tickers)
            if len(cmap) < len(tickers):
                sync_company_tickers(client, db)
                cmap = db.ticker_to_cik(tickers)
            universe_ciks = set(cmap.values())

        if args.command == "poll-latest":
            print(json.dumps(poll_latest_filings(client, db, count_per_form=args.count, universe_ciks=universe_ciks), indent=2))
            return

        if args.command == "watch":
            interval = args.interval if args.interval is not None else settings.poll_interval_seconds
            logging.info("watching SEC EDGAR every %.1fs (forms=%s)", interval, ",".join(settings.poll_forms))
            while True:
                poll_latest_filings(client, db, universe_ciks=universe_ciks)
                time.sleep(max(interval, 10.0))
    finally:
        db.close()


if __name__ == "__main__":
    main()
