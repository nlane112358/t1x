"""End-to-end tests for the t1x broker database recorder and SQL schema."""

from __future__ import annotations

from datetime import datetime, timedelta, timezone
import json
import os
from pathlib import Path
import re
import sqlite3
import sys
import tempfile
import threading
import time
import unittest
from urllib.request import urlopen

MONITORING_ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(MONITORING_ROOT / "recorder"))
sys.path.insert(0, str(MONITORING_ROOT / "tests"))

import recorder  # noqa: E402
from test_exporter import FakeBrokerServer, parse_metrics  # noqa: E402


def _parse_pg_columns(sql_text: str) -> dict[str, list[str]]:
    tables: dict[str, list[str]] = {}
    table_re = re.compile(
        r"CREATE TABLE IF NOT EXISTS\s+([a-z_]+)\s*\((.*?)\n\);",
        re.DOTALL,
    )
    for match in table_re.finditer(sql_text):
        table_name, body = match.groups()
        cols: list[str] = []
        for raw_line in body.splitlines():
            line = raw_line.strip().rstrip(",")
            if not line or line.startswith("--"):
                continue
            upper = line.upper()
            if upper.startswith(("PRIMARY KEY", "UNIQUE", "CHECK", "FOREIGN KEY", "CONSTRAINT")):
                continue
            cols.append(line.split()[0])
        tables[table_name] = cols
    return tables


class RecorderTests(unittest.TestCase):
    def setUp(self) -> None:
        self._tmpdir = tempfile.TemporaryDirectory()
        self.socket_path = os.path.join(self._tmpdir.name, "ibkrd.sock")
        self.db_path = os.path.join(self._tmpdir.name, "t1x.db")
        self.broker = FakeBrokerServer(self.socket_path)
        self.broker.account_response = {
            "DU123456": {
                "account": "DU123456",
                "base_currency": "USD",
                "net_liquidation": 100000.0,
                "buying_power": 200000.0,
                "available_funds": 80000.0,
                "init_margin_req": 20000.0,
                "maint_margin_req": 15000.0,
                "excess_liquidity": 85000.0,
                "gross_position_value": 55000.0,
                "total_cash_value": 45000.0,
                "cash_by_currency": {"USD": 40000.0, "EUR": 4500.0},
                "updated_at_ms": 1700000000000,
            }
        }
        self.broker.pnl_response = {
            "account": "DU123456",
            "account_pnl": {
                "account": "DU123456",
                "daily_pnl": -125.5,
                "unrealized_pnl": 350.25,
                "realized_pnl": -50.0,
                "updated_at_ms": 1700000001000,
            },
            "positions": [],
            "kill_switch_tripped": False,
        }
        self.broker.positions_response = [
            {
                "account": "DU123456",
                "con_id": 756733,
                "symbol": "SPY",
                "sec_type": "STK",
                "exchange": "ARCA",
                "currency": "USD",
                "position": 100.0,
                "avg_cost": 550.0,
                "market_value": 55350.25,
                "daily_pnl": -125.5,
                "unrealized_pnl": 350.25,
                "realized_pnl": None,
            }
        ]
        self.broker.orders_response = [
            {
                "order_id": 10,
                "perm_id": 9001,
                "parent_id": 0,
                "client_id": 1,
                "client_order_id": "sma-spy:1",
                "account": "DU123456",
                "contract": {"con_id": 756733, "symbol": "SPY", "sec_type": "STK", "exchange": "SMART", "currency": "USD"},
                "action": "BUY",
                "order_type": "LMT",
                "total_quantity": 100.0,
                "limit_price": 550.0,
                "stop_price": None,
                "tif": "DAY",
                "status": "Submitted",
                "filled": 0.0,
                "remaining": 100.0,
                "avg_fill_price": 0.0,
                "last_fill_price": 0.0,
                "why_held": "",
                "warning_text": "",
                "is_bracket_exit_leg": False,
                "updated_at_ms": 1700000000500,
            }
        ]
        self.broker.executions_response = [
            {
                "exec_id": "exec-100",
                "order_id": 10,
                "perm_id": 9001,
                "client_id": 1,
                "client_order_id": "sma-spy:1",
                "account": "DU123456",
                "contract": {"con_id": 756733, "symbol": "SPY", "sec_type": "STK", "exchange": "ARCA", "currency": "USD"},
                "side": "BOT",
                "shares": 100.0,
                "price": 550.0,
                "cum_qty": 100.0,
                "avg_price": 550.0,
                "exchange": "ARCA",
                "time": "20261228 11:30:00",
                "commission": None,
                "commission_currency": None,
                "realized_pnl": None,
            }
        ]

    def tearDown(self) -> None:
        self.broker.close()
        self._tmpdir.cleanup()

    def test_snapshot_event_persistence_and_upserts(self) -> None:
        cfg = recorder.RecorderConfig(
            socket_path=self.socket_path,
            database_url=f"sqlite:///{self.db_path}",
            snapshot_interval_seconds=60.0,
        )
        storage = recorder.build_storage(cfg)
        rec = recorder.BrokerRecorder(cfg, storage)
        server = recorder.ThreadingHTTPServer(("127.0.0.1", 0), recorder.make_handler(rec.metrics))
        port = server.server_address[1]
        http_thread = threading.Thread(target=server.serve_forever, daemon=True)
        http_thread.start()
        rec.start()
        try:
            deadline = time.monotonic() + 3.0
            while not (rec.metrics.event_stream_connected and rec.metrics.snapshots_written >= 1):
                if time.monotonic() >= deadline:
                    self.fail("recorder did not connect and write initial snapshot in time")
                time.sleep(0.05)

            # Publish order fill, commission report, and risk rejection events.
            self.broker.publish_event(
                {
                    "event": "order_status",
                    "seq": 10,
                    "ts": 1700000005000,
                    "data": {
                        **self.broker.orders_response[0],
                        "status": "Filled",
                        "filled": 100.0,
                        "remaining": 0.0,
                        "avg_fill_price": 550.0,
                        "updated_at_ms": 1700000005000,
                    },
                }
            )
            self.broker.publish_event(
                {
                    "event": "commission",
                    "seq": 11,
                    "ts": 1700000005100,
                    "data": {
                        "exec_id": "exec-100",
                        "currency": "USD",
                        "commission_and_fees": 1.25,
                        "realized_pnl": 42.5,
                    },
                }
            )
            self.broker.publish_event(
                {
                    "event": "risk",
                    "seq": 12,
                    "ts": 1700000005200,
                    "data": {
                        "type": "order_rejected",
                        "client_order_id": "sma-spy:2",
                        "symbol": "SPY",
                        "reason": "order notional exceeds max_order_notional",
                    },
                }
            )

            deadline = time.monotonic() + 3.0
            while rec.metrics.events_written < 3 and time.monotonic() < deadline:
                time.sleep(0.05)
            self.assertEqual(rec.metrics.events_written, 3)

            # A subsequent snapshot with null commission must not overwrite stored commission.
            self.assertTrue(rec.record_snapshot_once())

            with urlopen(f"http://127.0.0.1:{port}/healthz", timeout=2) as resp:
                self.assertEqual(resp.status, 200)
            with urlopen(f"http://127.0.0.1:{port}/metrics", timeout=2) as resp:
                metrics = parse_metrics(resp.read().decode("utf-8"))
            self.assertEqual(metrics[("t1x_recorder_db_connected", frozenset())], 1.0)
            self.assertEqual(metrics[("t1x_recorder_snapshots_written_total", frozenset())], 2.0)
            self.assertEqual(metrics[("t1x_recorder_events_written_total", frozenset())], 3.0)
            self.assertEqual(metrics[("t1x_recorder_write_errors_total", frozenset())], 0.0)
        finally:
            rec.stop()
            server.shutdown()
            server.server_close()

        conn = sqlite3.connect(self.db_path)
        try:
            self.assertEqual(conn.execute("SELECT COUNT(*) FROM broker_snapshots").fetchone()[0], 2)
            self.assertEqual(conn.execute("SELECT COUNT(*) FROM account_snapshots").fetchone()[0], 2)
            self.assertEqual(conn.execute("SELECT COUNT(*) FROM position_snapshots").fetchone()[0], 2)
            order_row = conn.execute(
                "SELECT status, filled, remaining, avg_fill_price, client_order_id FROM orders"
            ).fetchone()
            self.assertEqual(order_row, ("Filled", 100.0, 0.0, 550.0, "sma-spy:1"))

            exec_row = conn.execute(
                "SELECT commission, commission_currency, realized_pnl FROM executions WHERE exec_id = 'exec-100'"
            ).fetchone()
            self.assertEqual(exec_row, (1.25, "USD", 42.5))

            risk_event = conn.execute(
                "SELECT topic, symbol, event_type, payload FROM broker_events WHERE topic = 'risk'"
            ).fetchone()
            self.assertEqual(risk_event[0], "risk")
            self.assertEqual(risk_event[1], "SPY")
            self.assertEqual(risk_event[2], "order_rejected")
            self.assertIn("max_order_notional", json.loads(risk_event[3])["reason"])
        finally:
            conn.close()

    def test_prune_snapshots_preserves_orders_and_executions(self) -> None:
        storage = recorder.SqliteStorage(f"sqlite:///{self.db_path}")
        try:
            old_ts = datetime.now(timezone.utc) - timedelta(days=40)
            new_ts = datetime.now(timezone.utc)
            order_row = recorder._extract_order_row(self.broker.orders_response[0], old_ts)
            exec_row = recorder._extract_execution_row(self.broker.executions_response[0], old_ts)
            assert exec_row is not None
            storage.write_snapshot(
                recorder._extract_broker_snapshot_row({"connected": True}, old_ts),
                recorder._extract_account_snapshot_rows(self.broker.account_response, None, old_ts),
                recorder._extract_position_snapshot_rows(self.broker.positions_response, old_ts),
                [order_row],
                [exec_row],
            )
            storage.write_snapshot(
                recorder._extract_broker_snapshot_row({"connected": True}, new_ts),
                recorder._extract_account_snapshot_rows(self.broker.account_response, None, new_ts),
                recorder._extract_position_snapshot_rows(self.broker.positions_response, new_ts),
                [],
                [],
            )
            deleted = storage.prune_snapshots(datetime.now(timezone.utc) - timedelta(days=30))
            self.assertEqual(deleted, 3)

            conn = sqlite3.connect(self.db_path)
            try:
                self.assertEqual(conn.execute("SELECT COUNT(*) FROM broker_snapshots").fetchone()[0], 1)
                self.assertEqual(conn.execute("SELECT COUNT(*) FROM orders").fetchone()[0], 1)
                self.assertEqual(conn.execute("SELECT COUNT(*) FROM executions").fetchone()[0], 1)
            finally:
                conn.close()
        finally:
            storage.close()

    def test_schema_parity_dashboard_and_alerts(self) -> None:
        init_sql = (MONITORING_ROOT / "db" / "init.sql").read_text(encoding="utf-8")
        pg_tables = _parse_pg_columns(init_sql)

        conn = sqlite3.connect(":memory:")
        try:
            conn.executescript(recorder.SQLITE_SCHEMA_SQL)
            sqlite_tables = {
                row[0]: [c[1] for c in conn.execute(f"PRAGMA table_info({row[0]})").fetchall()]
                for row in conn.execute(
                    "SELECT name FROM sqlite_master WHERE type='table' AND name NOT LIKE 'sqlite_%'"
                ).fetchall()
            }
        finally:
            conn.close()

        self.assertEqual(pg_tables, sqlite_tables)

        dashboard_path = MONITORING_ROOT / "grafana" / "dashboards" / "t1x-trading-history.json"
        dashboard = json.loads(dashboard_path.read_text(encoding="utf-8"))
        seen_ids: set[int] = set()
        occupied: list[tuple[int, int, int, int, int]] = []
        table_ref_re = re.compile(r"\bFROM\s+([a-z_]+)\b", re.IGNORECASE)
        for panel in dashboard["panels"]:
            pid = panel["id"]
            self.assertNotIn(pid, seen_ids)
            seen_ids.add(pid)
            gp = panel["gridPos"]
            x, y, w, h = gp["x"], gp["y"], gp["w"], gp["h"]
            self.assertGreaterEqual(x, 0)
            self.assertGreater(w, 0)
            self.assertLessEqual(x + w, 24)
            for ox, oy, ow, oh, opid in occupied:
                self.assertFalse(
                    x < ox + ow and x + w > ox and y < oy + oh and y + h > oy,
                    f"panel {pid} overlaps panel {opid}",
                )
            occupied.append((x, y, w, h, pid))
            for target in panel.get("targets", []):
                sql = target.get("rawSql", "")
                for table in table_ref_re.findall(sql):
                    self.assertIn(table, pg_tables, f"unknown table {table} in panel {pid}")

        metrics_names = {
            name for name, _labels in parse_metrics(recorder.RecorderMetrics().render())
        }
        alerts_text = (MONITORING_ROOT / "prometheus" / "alerts.yml").read_text(encoding="utf-8")
        referenced_recorder = set(re.findall(r"\bt1x_recorder_[a-z0-9_]+\b", alerts_text))
        self.assertEqual(sorted(referenced_recorder - metrics_names), [])


if __name__ == "__main__":
    unittest.main()
