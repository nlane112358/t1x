"""Point-in-time SQLite store for raw SEC EDGAR filings and XBRL facts."""

from __future__ import annotations

from dataclasses import dataclass
from pathlib import Path
import sqlite3
from typing import Iterable, Sequence

SCHEMA_SQL = """
CREATE TABLE IF NOT EXISTS companies (
    cik TEXT PRIMARY KEY,
    ticker TEXT,
    title TEXT,
    sic TEXT,
    updated_at TEXT NOT NULL
);
CREATE INDEX IF NOT EXISTS idx_companies_ticker ON companies (ticker);

CREATE TABLE IF NOT EXISTS filings (
    accession TEXT PRIMARY KEY,
    cik TEXT NOT NULL,
    form TEXT NOT NULL,
    filed_date TEXT NOT NULL,
    report_date TEXT,
    fiscal_year INTEGER,
    fiscal_period TEXT,
    primary_doc TEXT,
    ingested_at TEXT NOT NULL
);
CREATE INDEX IF NOT EXISTS idx_filings_cik_filed ON filings (cik, filed_date DESC);
CREATE INDEX IF NOT EXISTS idx_filings_form_filed ON filings (form, filed_date DESC);

CREATE TABLE IF NOT EXISTS raw_facts (
    cik TEXT NOT NULL,
    metric TEXT NOT NULL,
    tag TEXT NOT NULL,
    namespace TEXT NOT NULL,
    unit TEXT NOT NULL,
    start_date TEXT NOT NULL,
    end_date TEXT NOT NULL,
    filed_date TEXT NOT NULL,
    form TEXT NOT NULL,
    accession TEXT NOT NULL,
    fy INTEGER,
    fp TEXT,
    value REAL NOT NULL,
    PRIMARY KEY (cik, metric, tag, unit, start_date, end_date, filed_date, accession)
);
CREATE INDEX IF NOT EXISTS idx_raw_facts_cik_metric_filed
    ON raw_facts (cik, metric, filed_date, end_date);
CREATE INDEX IF NOT EXISTS idx_raw_facts_metric_filed
    ON raw_facts (metric, filed_date);

CREATE TABLE IF NOT EXISTS sync_state (
    key TEXT PRIMARY KEY,
    value TEXT NOT NULL,
    updated_at TEXT NOT NULL
);
"""


@dataclass(frozen=True)
class RawFactRow:
    cik: str
    metric: str
    tag: str
    namespace: str
    unit: str
    start_date: str  # "" for instant (balance-sheet) facts
    end_date: str
    filed_date: str
    form: str
    accession: str
    fy: int | None
    fp: str | None
    value: float


class FundamentalsDB:
    """Thread-safe-ish single-writer SQLite PIT fundamentals store."""

    def __init__(self, path: str | Path = "data/fundamentals.db") -> None:
        self.path = str(path)
        if self.path != ":memory:":
            parent = Path(self.path).parent
            if str(parent) not in {"", "."}:
                parent.mkdir(parents=True, exist_ok=True)
        self.conn = sqlite3.connect(self.path)
        self.conn.execute("PRAGMA journal_mode=WAL;")
        self.conn.execute("PRAGMA synchronous=NORMAL;")
        self.conn.executescript(SCHEMA_SQL)
        self.conn.commit()

    def close(self) -> None:
        self.conn.close()

    def upsert_companies(self, rows: Iterable[tuple[str, str | None, str | None, str | None, str]]) -> int:
        batch = list(rows)
        if not batch:
            return 0
        self.conn.executemany(
            """
            INSERT INTO companies (cik, ticker, title, sic, updated_at)
            VALUES (?, ?, ?, ?, ?)
            ON CONFLICT (cik) DO UPDATE SET
                ticker = COALESCE(excluded.ticker, companies.ticker),
                title = COALESCE(excluded.title, companies.title),
                sic = COALESCE(excluded.sic, companies.sic),
                updated_at = excluded.updated_at
            """,
            batch,
        )
        self.conn.commit()
        return len(batch)

    def upsert_filings(
        self,
        rows: Iterable[tuple[str, str, str, str, str | None, int | None, str | None, str | None, str]],
    ) -> int:
        batch = list(rows)
        if not batch:
            return 0
        self.conn.executemany(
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
            batch,
        )
        self.conn.commit()
        return len(batch)

    def upsert_facts(self, rows: Iterable[RawFactRow]) -> int:
        batch = [
            (
                r.cik,
                r.metric,
                r.tag,
                r.namespace,
                r.unit,
                r.start_date,
                r.end_date,
                r.filed_date,
                r.form,
                r.accession,
                r.fy,
                r.fp,
                r.value,
            )
            for r in rows
        ]
        if not batch:
            return 0
        self.conn.executemany(
            """
            INSERT OR REPLACE INTO raw_facts (
                cik, metric, tag, namespace, unit, start_date, end_date,
                filed_date, form, accession, fy, fp, value
            ) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
            """,
            batch,
        )
        self.conn.commit()
        return len(batch)

    def has_accession(self, accession: str) -> bool:
        row = self.conn.execute(
            "SELECT 1 FROM filings WHERE accession = ? LIMIT 1", (accession,)
        ).fetchone()
        return row is not None

    def ticker_to_cik(self, tickers: Sequence[str] | None = None) -> dict[str, str]:
        if tickers:
            norm = [t.strip().upper().replace(".", "-") for t in tickers]
            placeholders = ",".join("?" for _ in norm)
            rows = self.conn.execute(
                f"SELECT ticker, cik FROM companies WHERE ticker IN ({placeholders})",
                norm,
            ).fetchall()
        else:
            rows = self.conn.execute(
                "SELECT ticker, cik FROM companies WHERE ticker IS NOT NULL"
            ).fetchall()
        return {str(t).upper(): str(c) for t, c in rows}

    def set_sync_state(self, key: str, value: str, updated_at: str) -> None:
        self.conn.execute(
            """
            INSERT INTO sync_state (key, value, updated_at)
            VALUES (?, ?, ?)
            ON CONFLICT (key) DO UPDATE SET
                value = excluded.value,
                updated_at = excluded.updated_at
            """,
            (key, value, updated_at),
        )
        self.conn.commit()

    def get_sync_state(self, key: str) -> str | None:
        row = self.conn.execute(
            "SELECT value FROM sync_state WHERE key = ?", (key,)
        ).fetchone()
        return str(row[0]) if row else None

    def fetch_facts_for_cik(self, cik: str, as_of_date: str | None = None) -> list[RawFactRow]:
        if as_of_date is not None:
            rows = self.conn.execute(
                """
                SELECT cik, metric, tag, namespace, unit, start_date, end_date,
                       filed_date, form, accession, fy, fp, value
                FROM raw_facts
                WHERE cik = ? AND filed_date <= ?
                ORDER BY filed_date ASC, end_date ASC
                """,
                (cik, as_of_date),
            ).fetchall()
        else:
            rows = self.conn.execute(
                """
                SELECT cik, metric, tag, namespace, unit, start_date, end_date,
                       filed_date, form, accession, fy, fp, value
                FROM raw_facts
                WHERE cik = ?
                ORDER BY filed_date ASC, end_date ASC
                """,
                (cik,),
            ).fetchall()
        return [RawFactRow(*r) for r in rows]

    def status_summary(self) -> dict[str, object]:
        companies = self.conn.execute("SELECT COUNT(*) FROM companies").fetchone()[0]
        filings = self.conn.execute("SELECT COUNT(*) FROM filings").fetchone()[0]
        facts = self.conn.execute("SELECT COUNT(*) FROM raw_facts").fetchone()[0]
        latest_filed = self.conn.execute("SELECT MAX(filed_date) FROM filings").fetchone()[0]
        latest_fact = self.conn.execute("SELECT MAX(filed_date) FROM raw_facts").fetchone()[0]
        return {
            "db_path": self.path,
            "companies": companies,
            "filings": filings,
            "raw_facts": facts,
            "latest_filing_date": latest_filed,
            "latest_fact_filed_date": latest_fact,
        }
