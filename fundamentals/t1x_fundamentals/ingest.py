"""Bulk archive streaming, per-CIK sync, and end-of-day/intraday SEC filing poller."""

from __future__ import annotations

from datetime import datetime, timezone
import json
import logging
from pathlib import Path
from typing import Iterable, Sequence
import zipfile

from .db import FundamentalsDB
from .sec_client import SecEdgarClient
from .xbrl import normalize_cik, parse_companyfacts_json

LOGGER = logging.getLogger("t1x_fundamentals.ingest")


def _utc_iso() -> str:
    return datetime.now(timezone.utc).isoformat(timespec="seconds")


def sync_company_tickers(client: SecEdgarClient, db: FundamentalsDB) -> int:
    """Fetch SEC company_tickers.json and populate companies CIK <-> ticker map.

    When multiple securities share one CIK (e.g. preferred shares or debt tickers
    like JPM-PD alongside JPM), keep the primary common ticker (preferring entries
    without '-' and appearing earliest in SEC's file order).
    """
    now = _utc_iso()
    entries = client.fetch_company_tickers()
    chosen: dict[str, tuple[str, str | None, str | None, str | None, str]] = {}
    for item in entries:
        cik_raw = item.get("cik_str")
        if cik_raw is None:
            continue
        cik = normalize_cik(cik_raw)
        ticker = str(item.get("ticker") or "").strip().upper().replace(".", "-") or None
        title = str(item.get("title") or "").strip() or None
        prev = chosen.get(cik)
        if prev is None:
            chosen[cik] = (cik, ticker, title, None, now)
        elif prev[1] and "-" in prev[1] and ticker and "-" not in ticker:
            # Replace preferred/class ticker with plain common ticker.
            chosen[cik] = (cik, ticker, title or prev[2], None, now)
    count = db.upsert_companies(chosen.values())
    db.set_sync_state("tickers_synced_at", now, now)
    LOGGER.info("synced %d SEC ticker mappings", count)
    return count


def ingest_companyfacts_payload(db: FundamentalsDB, payload: dict, *, ticker: str | None = None) -> tuple[int, int]:
    """Parse one CompanyFacts JSON payload and persist companies/filings/raw_facts."""
    now = _utc_iso()
    cik, entity_name, facts, filings = parse_companyfacts_json(payload)
    if not cik:
        return 0, 0
    db.upsert_companies([(cik, ticker, entity_name, None, now)])
    f_rows = [
        (accn, f_cik, form, filed, report_dt, fy, fp, doc, now)
        for accn, f_cik, form, filed, report_dt, fy, fp, doc in filings
    ]
    n_filings = db.upsert_filings(f_rows)
    n_facts = db.upsert_facts(facts)
    return n_filings, n_facts


def ingest_bulk_zip(
    db: FundamentalsDB,
    zip_path: str | Path,
    *,
    ciks: set[str] | None = None,
    max_companies: int | None = None,
) -> dict[str, int]:
    """Stream-ingest SEC bulk companyfacts.zip without extracting gigabytes to disk."""
    target_ciks = {normalize_cik(c) for c in ciks} if ciks else None
    companies_done = 0
    total_filings = 0
    total_facts = 0

    with zipfile.ZipFile(zip_path, "r") as zf:
        for name in zf.namelist():
            if not name.endswith(".json"):
                continue
            stem = Path(name).stem  # e.g. CIK0000320193
            if not stem.upper().startswith("CIK"):
                continue
            cik = normalize_cik(stem[3:])
            if target_ciks is not None and cik not in target_ciks:
                continue
            with zf.open(name) as handle:
                payload = json.load(handle)
            n_fil, n_fact = ingest_companyfacts_payload(db, payload)
            companies_done += 1
            total_filings += n_fil
            total_facts += n_fact
            if max_companies is not None and companies_done >= max_companies:
                break

    now = _utc_iso()
    db.set_sync_state("bulk_ingested_at", now, now)
    LOGGER.info(
        "bulk ingest done: companies=%d filings=%d raw_facts=%d",
        companies_done,
        total_filings,
        total_facts,
    )
    return {"companies": companies_done, "filings": total_filings, "raw_facts": total_facts}


def sync_universe(
    client: SecEdgarClient,
    db: FundamentalsDB,
    tickers: Sequence[str],
    *,
    cache_dir: str | Path | None = None,
) -> dict[str, int]:
    """Sync CompanyFacts JSON for a specified list of tickers (using ETags and optional disk cache)."""
    norm_tickers = [t.strip().upper().replace(".", "-") for t in tickers if t.strip()]
    ticker_map = db.ticker_to_cik(norm_tickers)
    if len(ticker_map) < len(norm_tickers):
        sync_company_tickers(client, db)
        ticker_map = db.ticker_to_cik(norm_tickers)

    cdir = Path(cache_dir) if cache_dir is not None else None
    if cdir is not None:
        cdir.mkdir(parents=True, exist_ok=True)

    synced = 0
    skipped = 0
    missing: list[str] = []
    total_facts = 0

    for ticker in norm_tickers:
        cik = ticker_map.get(ticker)
        if not cik:
            missing.append(ticker)
            continue
        etag_key = f"etag:companyfacts:{cik}"
        prev_etag = db.get_sync_state(etag_key)
        cache_file = (cdir / f"CIK{cik}.json") if cdir is not None else None

        payload, new_etag = client.fetch_company_facts(cik, etag=prev_etag)
        if payload is None:
            if cache_file is not None and cache_file.exists():
                payload = json.loads(cache_file.read_text(encoding="utf-8"))
                _nf, n_facts = ingest_companyfacts_payload(db, payload, ticker=ticker)
                total_facts += n_facts
                synced += 1
            else:
                skipped += 1
            continue

        if cache_file is not None:
            cache_file.write_text(json.dumps(payload), encoding="utf-8")
        _nf, n_facts = ingest_companyfacts_payload(db, payload, ticker=ticker)
        if new_etag:
            db.set_sync_state(etag_key, new_etag, _utc_iso())
        total_facts += n_facts
        synced += 1

    if missing:
        LOGGER.warning("tickers not found in SEC mapping (%d): %s", len(missing), ",".join(missing[:20]))
    LOGGER.info("universe sync complete: synced=%d skipped=%d missing=%d facts=%d", synced, skipped, len(missing), total_facts)
    return {"synced": synced, "skipped": skipped, "missing": len(missing), "raw_facts": total_facts}


def poll_latest_filings(
    client: SecEdgarClient,
    db: FundamentalsDB,
    *,
    forms: Iterable[str] | None = None,
    count_per_form: int = 100,
    universe_ciks: set[str] | None = None,
) -> dict[str, int]:
    """Poll EDGAR Atom feed for newly filed 10-K/10-Q/8-K filings and refresh changed CIKs immediately."""
    target_forms = tuple(forms) if forms is not None else client.settings.poll_forms
    allowed_ciks = {normalize_cik(c) for c in universe_ciks} if universe_ciks else None
    now = _utc_iso()

    seen_new_filings = 0
    refreshed_ciks: set[str] = set()
    total_facts = 0

    for form in target_forms:
        entries = client.fetch_latest_filings(form, count=count_per_form)
        for entry in entries:
            if allowed_ciks is not None and entry.cik not in allowed_ciks:
                continue
            if db.has_accession(entry.accession):
                continue
            db.upsert_filings(
                [(entry.accession, entry.cik, entry.form, entry.filed_date, None, None, None, entry.link, now)]
            )
            seen_new_filings += 1
            if entry.form in {"10-K", "10-Q", "10-K/A", "10-Q/A"}:
                refreshed_ciks.add(entry.cik)

    for cik in sorted(refreshed_ciks):
        payload, new_etag = client.fetch_company_facts(cik)
        if payload is not None:
            _nf, n_facts = ingest_companyfacts_payload(db, payload)
            total_facts += n_facts
            if new_etag:
                db.set_sync_state(f"etag:companyfacts:{cik}", new_etag, _utc_iso())

    db.set_sync_state("last_poll_at", now, now)
    LOGGER.info(
        "poll complete: new_filings=%d refreshed_ciks=%d facts=%d",
        seen_new_filings,
        len(refreshed_ciks),
        total_facts,
    )
    return {
        "new_filings": seen_new_filings,
        "refreshed_ciks": len(refreshed_ciks),
        "raw_facts": total_facts,
    }
