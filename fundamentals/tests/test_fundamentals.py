"""Offline unit & integration tests for t1x_fundamentals (PIT XBRL, ingestion, factors, backtest)."""

from __future__ import annotations

import json
import os
from pathlib import Path
import tempfile
import unittest
import zipfile

import numpy as np
import pandas as pd

from t1x_fundamentals import (
    FundamentalsDB,
    SecEdgarClient,
    Settings,
    build_pit_factor_panel,
    compute_pit_snapshot,
    derive_standalone_quarters,
    ingest_bulk_zip,
    ingest_companyfacts_payload,
    parse_companyfacts_json,
    parse_edgar_atom_feed,
    poll_latest_filings,
    run_long_only_picker,
    sync_company_tickers,
)
from t1x_fundamentals.sec_client import FilingEntry


def _sample_companyfacts(cik: int = 320193, name: str = "Test Corp") -> dict:
    return {
        "cik": cik,
        "entityName": name,
        "facts": {
            "dei": {
                "EntityCommonStockSharesOutstanding": {
                    "units": {
                        "shares": [
                            {"end": "2024-12-31", "val": 100.0, "accn": "a-2024-fy", "fy": 2024, "fp": "FY", "form": "10-K", "filed": "2025-02-15"},
                            {"end": "2025-12-31", "val": 100.0, "accn": "a-2025-fy", "fy": 2025, "fp": "FY", "form": "10-K", "filed": "2026-02-15"},
                        ]
                    }
                }
            },
            "us-gaap": {
                "RevenueFromContractWithCustomerExcludingAssessedTax": {
                    "units": {
                        "USD": [
                            # FY2024 cumulative spans (Q1=100, 6M=220 => Q2=120, 9M=350 => Q3=130, FY=500 => Q4=150)
                            {"start": "2024-01-01", "end": "2024-03-31", "val": 100.0, "accn": "a-2024-q1", "fy": 2024, "fp": "Q1", "form": "10-Q", "filed": "2024-05-01"},
                            {"start": "2024-01-01", "end": "2024-06-30", "val": 220.0, "accn": "a-2024-q2", "fy": 2024, "fp": "Q2", "form": "10-Q", "filed": "2024-08-01"},
                            {"start": "2024-01-01", "end": "2024-09-30", "val": 350.0, "accn": "a-2024-q3", "fy": 2024, "fp": "Q3", "form": "10-Q", "filed": "2024-11-01"},
                            {"start": "2024-01-01", "end": "2024-12-31", "val": 500.0, "accn": "a-2024-fy", "fy": 2024, "fp": "FY", "form": "10-K", "filed": "2025-02-15"},
                            # FY2025 (Q1 filed 2025-05-01, FY filed 2026-02-15)
                            {"start": "2025-01-01", "end": "2025-03-31", "val": 130.0, "accn": "a-2025-q1", "fy": 2025, "fp": "Q1", "form": "10-Q", "filed": "2025-05-01"},
                            {"start": "2025-01-01", "end": "2025-06-30", "val": 270.0, "accn": "a-2025-q2", "fy": 2025, "fp": "Q2", "form": "10-Q", "filed": "2025-08-01"},
                            {"start": "2025-01-01", "end": "2025-09-30", "val": 420.0, "accn": "a-2025-q3", "fy": 2025, "fp": "Q3", "form": "10-Q", "filed": "2025-11-01"},
                            {"start": "2025-01-01", "end": "2025-12-31", "val": 600.0, "accn": "a-2025-fy", "fy": 2025, "fp": "FY", "form": "10-K", "filed": "2026-02-15"},
                        ]
                    }
                },
                "NetIncomeLoss": {
                    "units": {
                        "USD": [
                            {"start": "2024-01-01", "end": "2024-12-31", "val": 100.0, "accn": "a-2024-fy", "fy": 2024, "fp": "FY", "form": "10-K", "filed": "2025-02-15"},
                            {"start": "2025-01-01", "end": "2025-12-31", "val": 140.0, "accn": "a-2025-fy", "fy": 2025, "fp": "FY", "form": "10-K", "filed": "2026-02-15"},
                        ]
                    }
                },
                "Assets": {
                    "units": {
                        "USD": [
                            {"end": "2024-12-31", "val": 1000.0, "accn": "a-2024-fy", "fy": 2024, "fp": "FY", "form": "10-K", "filed": "2025-02-15"},
                            {"end": "2025-12-31", "val": 1100.0, "accn": "a-2025-fy", "fy": 2025, "fp": "FY", "form": "10-K", "filed": "2026-02-15"},
                        ]
                    }
                },
                "StockholdersEquity": {
                    "units": {
                        "USD": [
                            {"end": "2024-12-31", "val": 600.0, "accn": "a-2024-fy", "fy": 2024, "fp": "FY", "form": "10-K", "filed": "2025-02-15"},
                            {"end": "2025-12-31", "val": 700.0, "accn": "a-2025-fy", "fy": 2025, "fp": "FY", "form": "10-K", "filed": "2026-02-15"},
                        ]
                    }
                },
            },
        },
    }


class FundamentalsTests(unittest.TestCase):
    def test_user_agent_validation(self) -> None:
        with self.assertRaises(ValueError):
            SecEdgarClient(Settings(user_agent=""))
        with self.assertRaises(ValueError):
            SecEdgarClient(Settings(user_agent="t1x-fundamentals user@example.com"))

    def test_ytd_differencing_and_strict_point_in_time(self) -> None:
        _cik, _name, facts, _filings = parse_companyfacts_json(_sample_companyfacts())
        q_2024 = [q for q in derive_standalone_quarters(facts, "revenue") if q.end_date.startswith("2024")]
        self.assertEqual([q.value for q in q_2024], [100.0, 120.0, 130.0, 150.0])

        # Day BEFORE FY2025 10-K is filed -> MUST still see Q4'24 + Q1'25..Q3'25 (570) and NI (100).
        snap_before = compute_pit_snapshot(facts, "2026-02-14")
        self.assertEqual(snap_before["revenue_ttm"], 570.0)  # Q4'24 (150) + Q1'25 (130) + Q2'25 (140) + Q3'25 (150) = 570
        self.assertEqual(snap_before["net_income_ttm"], 100.0)

        # Day FY2025 10-K IS filed -> MUST now see FY2025 revenue (600) and NI (140).
        snap_after = compute_pit_snapshot(facts, "2026-02-15")
        self.assertEqual(snap_after["revenue_ttm"], 600.0)
        self.assertEqual(snap_after["revenue_prev_ttm"], 500.0)
        self.assertEqual(snap_after["net_income_ttm"], 140.0)

    def test_ytd_q4_exact_arithmetic(self) -> None:
        _cik, _name, facts, _filings = parse_companyfacts_json(_sample_companyfacts())
        # Q4'24 = 500-350 = 150; Q1'25 = 130; Q2'25 = 270-130 = 140; Q3'25 = 420-270 = 150 => sum = 570
        snap_before = compute_pit_snapshot(facts, "2026-02-14")
        self.assertAlmostEqual(float(snap_before["revenue_ttm"]), 570.0, places=9)

    def test_bulk_zip_streaming_ingest(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            zip_path = os.path.join(tmp, "companyfacts.zip")
            with zipfile.ZipFile(zip_path, "w") as zf:
                zf.writestr("CIK0000320193.json", json.dumps(_sample_companyfacts(320193, "Apple Test")))
                zf.writestr("CIK0000789019.json", json.dumps(_sample_companyfacts(789019, "MSFT Test")))
            db = FundamentalsDB(os.path.join(tmp, "f.db"))
            try:
                res = ingest_bulk_zip(db, zip_path, ciks={"320193"})
                self.assertEqual(res["companies"], 1)
                self.assertGreater(res["raw_facts"], 0)
                self.assertEqual(db.status_summary()["companies"], 1)
            finally:
                db.close()

    def test_atom_feed_parser(self) -> None:
        xml = """<?xml version="1.0" encoding="ISO-8859-1"?>
        <feed xmlns="http://www.w3.org/2005/Atom">
          <entry>
            <category term="10-K" />
            <id>urn:tag:sec.gov,2008:accession-number=0000320193-26-000010</id>
            <link rel="alternate" type="text/html" href="https://www.sec.gov/Archives/edgar/data/320193/000032019326000010/0000320193-26-000010-index.htm"/>
            <title>10-K - Apple Inc. (0000320193) (Filer)</title>
            <updated>2026-02-15T16:30:12-05:00</updated>
          </entry>
        </feed>
        """
        entries = parse_edgar_atom_feed(xml)
        self.assertEqual(len(entries), 1)
        self.assertEqual(entries[0].cik, "0000320193")
        self.assertEqual(entries[0].form, "10-K")
        self.assertEqual(entries[0].accession, "0000320193-26-000010")
        self.assertEqual(entries[0].filed_date, "2026-02-15")

    def test_factor_panel_and_backtest_accounting(self) -> None:
        db = FundamentalsDB(":memory:")
        try:
            for idx, (cik, ticker, ni) in enumerate([(1, "AAA", 200.0), (2, "BBB", 50.0), (3, "CCC", 10.0)]):
                payload = _sample_companyfacts(cik, ticker)
                payload["facts"]["us-gaap"]["NetIncomeLoss"]["units"]["USD"][-1]["val"] = ni
                payload["facts"]["us-gaap"]["NetIncomeLoss"]["units"]["USD"][0]["val"] = ni
                ingest_companyfacts_payload(db, payload, ticker=ticker)

            dates = pd.bdate_range("2025-03-01", "2026-06-30")
            raw_px = pd.DataFrame(
                {
                    "AAA": np.linspace(10.0, 20.0, len(dates)),
                    "BBB": np.linspace(10.0, 12.0, len(dates)),
                    "CCC": np.linspace(10.0, 8.0, len(dates)),
                },
                index=dates,
            )
            rb_dates = pd.date_range("2025-04-01", "2026-05-01", freq="ME").strftime("%Y-%m-%d").tolist()
            panel = build_pit_factor_panel(db, ["AAA", "BBB", "CCC"], rb_dates, raw_px, raw_px)
            self.assertFalse(panel.empty)
            res = run_long_only_picker(panel, raw_px, top_n=1, min_names=3, cost_bps=0.0)
            # AAA has highest NI, ROE, and momentum -> selected exclusively -> doubles cleanly
            self.assertGreater(res.metrics["total_return_pct"], 50.0)
        finally:
            db.close()

    def test_split_gap_adjusts_shares_between_filing_and_rebalance(self) -> None:
        db = FundamentalsDB(":memory:")
        try:
            ingest_companyfacts_payload(db, _sample_companyfacts(320193, "Split Corp"), ticker="SPLT")
            dates = pd.bdate_range("2025-03-01", "2025-05-01")
            # Pre-split price = $100 with 100 shares => $10,000 market cap.
            # 10-for-1 split on 2025-03-20 drops raw price to $10 while filed shares (end 2024-12-31) are still 100.
            raw_vals = np.where(dates >= pd.Timestamp("2025-03-20"), 10.0, 100.0)
            raw_px = pd.DataFrame({"SPLT": raw_vals}, index=dates)
            adj_px = pd.DataFrame({"SPLT": np.full(len(dates), 10.0)}, index=dates)
            splits = pd.DataFrame({"SPLT": [10.0]}, index=[pd.Timestamp("2025-03-20")])

            panel = build_pit_factor_panel(
                db, ["SPLT"], ["2025-03-14", "2025-03-28"], raw_px, adj_px, splits=splits
            )
            self.assertAlmostEqual(float(panel.loc[(pd.Timestamp("2025-03-14"), "SPLT"), "market_cap"]), 10_000.0)
            self.assertAlmostEqual(float(panel.loc[(pd.Timestamp("2025-03-28"), "SPLT"), "market_cap"]), 10_000.0)
        finally:
            db.close()

    def test_poll_latest_filings_dedup_and_refresh(self) -> None:
        class FakeClient:
            settings = Settings(user_agent="t1x-test tester@mydomain.org", poll_forms=("10-Q", "8-K"))

            def __init__(self) -> None:
                self.refreshed: list[str] = []

            def fetch_latest_filings(self, form: str, count: int = 100) -> list[FilingEntry]:
                if form == "10-Q":
                    return [
                        FilingEntry("acc-10q-1", "0000320193", "10-Q", "2026-05-01", "10-Q", "https://sec/1"),
                    ]
                return [
                    FilingEntry("acc-8k-1", "0000789019", "8-K", "2026-05-01", "8-K", "https://sec/2"),
                ]

            def fetch_company_facts(self, cik: str):
                self.refreshed.append(cik)
                return _sample_companyfacts(int(cik), "Refreshed Corp"), "etag-1"

        db = FundamentalsDB(":memory:")
        try:
            client = FakeClient()
            res1 = poll_latest_filings(client, db)
            self.assertEqual(res1["new_filings"], 2)
            self.assertEqual(res1["refreshed_ciks"], 1)
            self.assertEqual(client.refreshed, ["0000320193"])
            self.assertEqual(db.get_sync_state("etag:companyfacts:0000320193"), "etag-1")

            # Second poll sees identical accessions -> zero new filings, zero API refreshes.
            res2 = poll_latest_filings(client, db)
            self.assertEqual(res2["new_filings"], 0)
            self.assertEqual(res2["refreshed_ciks"], 0)
        finally:
            db.close()

    def test_sync_company_tickers_prefers_common_over_preferred(self) -> None:
        class FakeClient:
            def fetch_company_tickers(self):
                return [
                    {"cik_str": 19617, "ticker": "JPM", "title": "JPMORGAN CHASE & CO"},
                    {"cik_str": 19617, "ticker": "JPM-PD", "title": "JPMORGAN CHASE & CO"},
                    {"cik_str": 70858, "ticker": "BAC-PL", "title": "BANK OF AMERICA CORP"},
                    {"cik_str": 70858, "ticker": "BAC", "title": "BANK OF AMERICA CORP"},
                ]

        db = FundamentalsDB(":memory:")
        try:
            sync_company_tickers(FakeClient(), db)
            cmap = db.ticker_to_cik(["JPM", "BAC", "JPM-PD", "BAC-PL"])
            self.assertEqual(cmap, {"JPM": "0000019617", "BAC": "0000070858"})
        finally:
            db.close()


if __name__ == "__main__":
    unittest.main()
