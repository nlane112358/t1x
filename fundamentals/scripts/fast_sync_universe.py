"""Fast polite SEC EDGAR CompanyFacts universe sync (parallel HTTP download + single-tx SQLite load)."""

from __future__ import annotations

import argparse
from concurrent.futures import ThreadPoolExecutor, as_completed
from datetime import datetime, timezone
import json
from pathlib import Path
import sqlite3
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from t1x_fundamentals.config import Settings
from t1x_fundamentals.db import FundamentalsDB
from t1x_fundamentals.ingest import sync_company_tickers
from t1x_fundamentals.sec_client import COMPANY_FACTS_URL, SecEdgarClient
from t1x_fundamentals.xbrl import normalize_cik, parse_companyfacts_json


def _utc_iso() -> str:
    return datetime.now(timezone.utc).isoformat(timespec="seconds")


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--tickers-file", default="fundamentals/data/universe.txt")
    parser.add_argument("--constituents-csv", default=None, help="Optional CSV with Symbol,CIK columns")
    parser.add_argument("--db", default="fundamentals/data/fundamentals.db")
    parser.add_argument("--cache-dir", default="fundamentals/data/cache")
    parser.add_argument("--user-agent", required=True)
    parser.add_argument("--workers", type=int, default=4)
    parser.add_argument("--max-rps", type=float, default=5.0)
    args = parser.parse_args()

    t0 = time.monotonic()
    settings = Settings(user_agent=args.user_agent, db_path=Path(args.db), max_requests_per_sec=min(args.max_rps, 8.0))
    client = SecEdgarClient(settings)
    db = FundamentalsDB(settings.db_path)

    cmap: dict[str, str] = {}
    if args.constituents_csv:
        import csv
        tickers = []
        with open(args.constituents_csv, encoding="utf-8") as fh:
            for row in csv.DictReader(fh):
                sym = row["Symbol"].strip().upper().replace(".", "-")
                cik_val = normalize_cik(row["CIK"])
                tickers.append(sym)
                cmap[sym] = cik_val
        tickers = sorted(set(tickers))
    else:
        tickers = [
            line.strip().upper().replace(".", "-")
            for line in Path(args.tickers_file).read_text(encoding="utf-8").splitlines()
            if line.strip() and not line.strip().startswith("#")
        ]
        cmap = db.ticker_to_cik(tickers)
        if len(cmap) < len(tickers):
            sync_company_tickers(client, db)
            cmap = db.ticker_to_cik(tickers)

    missing_tickers = [t for t in tickers if t not in cmap]
    if missing_tickers:
        print(f"Tickers not in SEC ticker map ({len(missing_tickers)}): {missing_tickers}")

    cache_dir = Path(args.cache_dir)
    cache_dir.mkdir(parents=True, exist_ok=True)

    # Deduplicate CIKs (e.g., GOOG/GOOGL share CIK)
    to_fetch: list[str] = []
    seen_ciks: set[str] = set()
    for t in tickers:
        cik = cmap.get(t)
        if not cik or cik in seen_ciks:
            continue
        seen_ciks.add(cik)
        cf = cache_dir / f"CIK{cik}.json"
        if not cf.exists() or cf.stat().st_size < 20:
            to_fetch.append(cik)

    print(f"Unique CIKs: {len(seen_ciks)}, cached: {len(seen_ciks) - len(to_fetch)}, to download: {len(to_fetch)}")

    def fetch_one(cik: str) -> tuple[str, str]:
        padded = normalize_cik(cik)
        dest = cache_dir / f"CIK{padded}.json"
        tmp = dest.with_suffix(".json.part")
        url = COMPANY_FACTS_URL.format(cik=padded)
        resp = client._get(url)
        if resp.status_code == 404:
            return cik, "404"
        resp.raise_for_status()
        raw = resp.content
        tmp.write_bytes(raw)
        tmp.replace(dest)
        return cik, "ok"

    downloaded = 0
    not_found = 0
    errors = 0
    if to_fetch:
        with ThreadPoolExecutor(max_workers=args.workers) as pool:
            futs = [pool.submit(fetch_one, cik) for cik in to_fetch]
            for idx, fut in enumerate(as_completed(futs), 1):
                try:
                    _cik, status = fut.result()
                    if status == "ok":
                        downloaded += 1
                    else:
                        not_found += 1
                except Exception as exc:
                    errors += 1
                    print(f"  WARN download error: {exc}")
                if idx % 50 == 0 or idx == len(to_fetch):
                    print(f"  downloaded {idx}/{len(to_fetch)} (ok={downloaded}, 404={not_found}, err={errors}, {time.monotonic() - t0:.1f}s)")

    # Bulk SQLite ingest inside a single transaction (drop secondary indexes first for speed).
    t1 = time.monotonic()
    conn = db.conn
    conn.execute("PRAGMA cache_size=-256000;")
    conn.execute("PRAGMA temp_store=MEMORY;")
    conn.execute("PRAGMA synchronous=OFF;")
    conn.execute("DROP INDEX IF EXISTS idx_raw_facts_cik_metric_filed;")
    conn.execute("DROP INDEX IF EXISTS idx_raw_facts_metric_filed;")
    conn.execute("DROP INDEX IF EXISTS idx_filings_cik_filed;")
    conn.execute("DROP INDEX IF EXISTS idx_filings_form_filed;")
    conn.execute("DROP INDEX IF EXISTS idx_companies_ticker;")
    conn.commit()

    now = _utc_iso()
    conn.execute("BEGIN;")
    total_facts = 0
    total_filings = 0
    ingested_ciks: set[str] = set()
    # Map ticker -> CIK cleanly; keep primary tickers mapped in companies table.
    for t in tickers:
        cik = cmap.get(t)
        if not cik:
            continue
        if cik in ingested_ciks:
            # Ensure alternate ticker row isn't lost if needed; companies PK is cik.
            continue
        ingested_ciks.add(cik)
        cf = cache_dir / f"CIK{cik}.json"
        if not cf.exists():
            continue
        payload = json.loads(cf.read_text(encoding="utf-8"))
        _cik, entity_name, facts, filings = parse_companyfacts_json(payload)
        conn.execute(
            """
            INSERT INTO companies (cik, ticker, title, sic, updated_at)
            VALUES (?, ?, ?, NULL, ?)
            ON CONFLICT (cik) DO UPDATE SET
                ticker = COALESCE(excluded.ticker, companies.ticker),
                title = COALESCE(excluded.title, companies.title),
                updated_at = excluded.updated_at
            """,
            (_cik, t, entity_name, now),
        )
        if filings:
            conn.executemany(
                """
                INSERT INTO filings (
                    accession, cik, form, filed_date, report_date,
                    fiscal_year, fiscal_period, primary_doc, ingested_at
                ) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?)
                ON CONFLICT (accession) DO UPDATE SET
                    report_date = COALESCE(excluded.report_date, filings.report_date),
                    fiscal_year = COALESCE(excluded.fiscal_year, filings.fiscal_year),
                    fiscal_period = COALESCE(excluded.fiscal_period, filings.fiscal_period),
                    primary_doc = COALESCE(excluded.primary_doc, filings.primary_doc)
                """,
                [(a, fc, fm, fd, rd, fy, fp, doc, now) for a, fc, fm, fd, rd, fy, fp, doc in filings],
            )
            total_filings += len(filings)
        if facts:
            conn.executemany(
                """
                INSERT OR REPLACE INTO raw_facts (
                    cik, metric, tag, namespace, unit, start_date, end_date,
                    filed_date, form, accession, fy, fp, value
                ) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
                """,
                [
                    (r.cik, r.metric, r.tag, r.namespace, r.unit, r.start_date, r.end_date, r.filed_date, r.form, r.accession, r.fy, r.fp, r.value)
                    for r in facts
                ],
            )
            total_facts += len(facts)

    conn.execute(
        """
        INSERT INTO sync_state (key, value, updated_at)
        VALUES ('universe_synced_at', ?, ?)
        ON CONFLICT (key) DO UPDATE SET value=excluded.value, updated_at=excluded.updated_at
        """,
        (now, now),
    )
    conn.commit()
    print(f"Bulk row load done: ciks={len(ingested_ciks)} filings={total_filings} facts={total_facts} ({time.monotonic() - t1:.1f}s)")

    t2 = time.monotonic()
    conn.executescript(
        """
        CREATE INDEX IF NOT EXISTS idx_companies_ticker ON companies (ticker);
        CREATE INDEX IF NOT EXISTS idx_filings_cik_filed ON filings (cik, filed_date DESC);
        CREATE INDEX IF NOT EXISTS idx_filings_form_filed ON filings (form, filed_date DESC);
        CREATE INDEX IF NOT EXISTS idx_raw_facts_cik_metric_filed ON raw_facts (cik, metric, filed_date, end_date);
        CREATE INDEX IF NOT EXISTS idx_raw_facts_metric_filed ON raw_facts (metric, filed_date);
        ANALYZE;
        """
    )
    conn.execute("PRAGMA synchronous=NORMAL;")
    conn.commit()
    print(f"Indexes rebuilt in {time.monotonic() - t2:.1f}s; total elapsed {time.monotonic() - t0:.1f}s")
    print(json.dumps(db.status_summary(), indent=2))
    db.close()


if __name__ == "__main__":
    main()
