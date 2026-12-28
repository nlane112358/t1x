"""End-to-end tests for the t1x broker Prometheus exporter and dashboard configs."""

from __future__ import annotations

import json
import os
from pathlib import Path
import re
import socket
import sys
import tempfile
import threading
import time
import unittest
from urllib.error import HTTPError
from urllib.request import urlopen

MONITORING_ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(MONITORING_ROOT / "exporter"))

import exporter  # noqa: E402


class FakeBrokerServer:
    """Minimal NDJSON Unix domain socket server matching broker/src/ipc.cpp."""

    def __init__(self, socket_path: str) -> None:
        self.socket_path = socket_path
        self.commands_seen: list[dict] = []
        self.fail_health = False
        self.connected = True
        self.account_response: dict = {}
        self.pnl_response: dict = {
            "account": "DU123456",
            "account_pnl": None,
            "positions": [],
            "kill_switch_tripped": False,
        }
        self.positions_response: list = []
        self.orders_response: list = []
        self.executions_response: list = []
        self._lock = threading.Lock()
        self._subscribers: list[socket.socket] = []
        self._stop = threading.Event()
        self._server_sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self._server_sock.bind(self.socket_path)
        self._server_sock.listen(16)
        self._server_sock.settimeout(0.2)
        self._thread = threading.Thread(target=self._accept_loop, daemon=True)
        self._thread.start()

    def close(self) -> None:
        self._stop.set()
        with self._lock:
            subs = list(self._subscribers)
            self._subscribers.clear()
        for sub in subs:
            try:
                sub.close()
            except OSError:
                pass
        try:
            self._server_sock.close()
        except OSError:
            pass
        self._thread.join(timeout=2.0)
        if os.path.exists(self.socket_path):
            os.unlink(self.socket_path)

    def publish_event(self, event: dict) -> None:
        raw = (json.dumps(event) + "\n").encode("utf-8")
        with self._lock:
            alive = []
            for sub in self._subscribers:
                try:
                    sub.sendall(raw)
                    alive.append(sub)
                except OSError:
                    pass
            self._subscribers = alive

    def _accept_loop(self) -> None:
        while not self._stop.is_set():
            try:
                conn, _ = self._server_sock.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            threading.Thread(target=self._handle_conn, args=(conn,), daemon=True).start()

    def _handle_conn(self, conn: socket.socket) -> None:
        conn.settimeout(0.5)
        buf = bytearray()
        is_subscriber = False
        try:
            while not self._stop.is_set():
                if b"\n" not in buf:
                    try:
                        chunk = conn.recv(65536)
                    except socket.timeout:
                        continue
                    if not chunk:
                        break
                    buf.extend(chunk)
                    continue
                idx = buf.find(b"\n")
                raw_line = bytes(buf[:idx])
                del buf[: idx + 1]
                if not raw_line.strip():
                    continue
                req = json.loads(raw_line.decode("utf-8"))
                with self._lock:
                    self.commands_seen.append(req)
                cmd = req.get("cmd")
                if cmd == "subscribe":
                    ack = {
                        "ok": True,
                        "data": {"subscribed": True, "topics": req.get("topics", [])},
                    }
                    conn.sendall((json.dumps(ack) + "\n").encode("utf-8"))
                    with self._lock:
                        self._subscribers.append(conn)
                    is_subscriber = True
                    while not self._stop.is_set():
                        time.sleep(0.05)
                    break
                resp = self._dispatch(cmd)
                conn.sendall((json.dumps(resp) + "\n").encode("utf-8"))
        except OSError:
            pass
        finally:
            if not is_subscriber:
                try:
                    conn.close()
                except OSError:
                    pass

    def _dispatch(self, cmd: str | None) -> dict:
        if cmd == "health":
            if self.fail_health:
                return {"ok": False, "error": "health failed"}
            return {
                "ok": True,
                "data": {
                    "connected": self.connected,
                    "server_version": 176,
                    "next_order_id": 42,
                    "default_account": "DU123456",
                    "position_count": len(self.positions_response),
                    "account_count": len(self.account_response),
                    "open_order_count": len(self.orders_response),
                    "execution_count": len(self.executions_response),
                    "subscriber_count": 2,
                    "risk": {
                        "trading_enabled": False,
                        "allow_trading": False,
                        "read_only_api": True,
                        "kill_switch_tripped": False,
                        "kill_switch_reason": "",
                        "last_daily_pnl": -125.5,
                        "last_net_liquidation": 100000.0,
                        "max_order_notional": 25000.0,
                        "max_position_size": 1000.0,
                        "max_daily_drawdown": 2000.0,
                        "max_daily_drawdown_pct": 0.05,
                        "symbol_allowlist": ["SPY", "QQQ"],
                        "tracked_client_order_ids": 7,
                    },
                    "pacing": {
                        "messages_last_1s": 5,
                        "max_messages_per_1s": 40,
                        "historical_last_10m": 12,
                        "max_historical_per_10m": 50,
                        "active_mkt_data_lines": 3,
                        "max_mkt_data_lines": 80,
                        "active_tick_by_tick_lines": 1,
                        "max_tick_by_tick_lines": 4,
                        "active_bar_streams": 2,
                        "violations": 1,
                        "cooldown_remaining_ms": 2500,
                    },
                    "last_error": None,
                },
            }
        if cmd == "positions":
            return {"ok": True, "data": self.positions_response}
        if cmd == "account":
            return {"ok": True, "data": self.account_response}
        if cmd == "pnl":
            return {"ok": True, "data": self.pnl_response}
        if cmd == "open_orders":
            return {"ok": True, "data": self.orders_response}
        if cmd == "executions":
            return {"ok": True, "data": self.executions_response}
        return {"ok": False, "error": f"unknown cmd {cmd}"}


def parse_metrics(text: str) -> dict[tuple[str, frozenset[tuple[str, str]]], float]:
    """Parse Prometheus exposition text into {(metric_name, labels): value}."""
    result: dict[tuple[str, frozenset[tuple[str, str]]], float] = {}
    sample_re = re.compile(r'^([a-zA-Z_:][a-zA-Z0-9_:]*)(?:\{([^}]*)\})?\s+(.+)$')
    label_re = re.compile(r'([a-zA-Z_][a-zA-Z0-9_]*)="((?:\\.|[^"\\])*)"')
    for line in text.splitlines():
        if not line or line.startswith("#"):
            continue
        match = sample_re.match(line)
        if not match:
            raise AssertionError(f"invalid Prometheus line: {line!r}")
        name, raw_labels, raw_val = match.groups()
        labels: set[tuple[str, str]] = set()
        if raw_labels:
            for k, v in label_re.findall(raw_labels):
                unescaped = v.replace('\\"', '"').replace("\\n", "\n").replace("\\\\", "\\")
                labels.add((k, unescaped))
        result[(name, frozenset(labels))] = float(raw_val)
    return result


class ExporterTests(unittest.TestCase):
    def setUp(self) -> None:
        self._tmpdir = tempfile.TemporaryDirectory()
        self.socket_path = os.path.join(self._tmpdir.name, "ibkrd.sock")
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
                "status": "Submitted",
                "action": "BUY",
                "order_type": "LMT",
                "contract": {"symbol": "SPY"},
            },
            {
                "order_id": 11,
                "status": "Filled",
                "action": "SELL",
                "order_type": "MKT",
                "contract": {"symbol": "QQQ"},
            },
        ]
        self.broker.executions_response = [
            {
                "exec_id": "exec-1",
                "contract": {"symbol": "SPY", "currency": "USD"},
                "side": "BOT",
                "shares": 100.0,
                "commission": 1.25,
                "commission_currency": "USD",
                "realized_pnl": None,
            },
            {
                "exec_id": "exec-2",
                "contract": {"symbol": "QQQ", "currency": "USD"},
                "side": "SLD",
                "shares": 50.0,
                "commission": 1.0,
                "commission_currency": "USD",
                "realized_pnl": 75.5,
            },
        ]

    def tearDown(self) -> None:
        self.broker.close()
        self._tmpdir.cleanup()

    def test_full_scrape_and_metric_values(self) -> None:
        cfg = exporter.ExporterConfig(
            socket_path=self.socket_path,
            enable_event_stream=False,
        )
        exp = exporter.BrokerExporter(cfg)
        metrics = parse_metrics(exp.collect())

        self.assertEqual(metrics[("t1x_exporter_up", frozenset())], 1.0)
        self.assertEqual(metrics[("t1x_exporter_scrape_success", frozenset())], 1.0)
        self.assertEqual(metrics[("t1x_broker_connected", frozenset())], 1.0)
        self.assertEqual(metrics[("t1x_broker_server_version", frozenset())], 176.0)
        self.assertEqual(metrics[("t1x_broker_risk_symbol_allowlist_size", frozenset())], 2.0)
        self.assertEqual(metrics[("t1x_broker_pacing_violations_total", frozenset())], 1.0)
        self.assertEqual(metrics[("t1x_broker_pacing_cooldown_remaining_seconds", frozenset())], 2.5)
        self.assertEqual(
            metrics[(
                "t1x_broker_account_net_liquidation",
                frozenset({("account", "DU123456"), ("base_currency", "USD")}),
            )],
            100000.0,
        )
        self.assertEqual(
            metrics[(
                "t1x_broker_account_cash_by_currency",
                frozenset({("account", "DU123456"), ("currency", "EUR")}),
            )],
            4500.0,
        )
        self.assertEqual(
            metrics[("t1x_broker_account_daily_pnl", frozenset({("account", "DU123456")}))],
            -125.5,
        )
        self.assertEqual(metrics[("t1x_broker_orders_working", frozenset())], 1.0)
        self.assertEqual(
            metrics[("t1x_broker_orders_by_status", frozenset({("status", "Submitted")}))],
            1.0,
        )
        self.assertEqual(metrics[("t1x_broker_executions_cached", frozenset())], 2.0)
        self.assertEqual(
            metrics[("t1x_broker_execution_commission_sum", frozenset({("currency", "USD")}))],
            2.25,
        )
        self.assertEqual(
            metrics[("t1x_broker_execution_realized_pnl_sum", frozenset({("currency", "USD")}))],
            75.5,
        )

        # Ensure optional null position field is omitted rather than emitted as NaN.
        realized_pos_keys = [
            k for k in metrics if k[0] == "t1x_broker_position_realized_pnl"
        ]
        self.assertEqual(realized_pos_keys, [])

        # Confirm exporter always requests refresh=False for cached endpoints.
        for req in self.broker.commands_seen:
            if req["cmd"] in {"account", "pnl", "open_orders", "executions"}:
                self.assertIs(req.get("refresh"), False)

    def test_event_stream_and_http_endpoints(self) -> None:
        cfg = exporter.ExporterConfig(
            socket_path=self.socket_path,
            host="127.0.0.1",
            port=0,
            enable_event_stream=True,
        )
        state = exporter.EventStreamState()
        stream = exporter.EventStreamClient(cfg, state)
        exp = exporter.BrokerExporter(cfg, state)
        server = exporter.ThreadingHTTPServer(("127.0.0.1", 0), exporter.make_handler(exp))
        port = server.server_address[1]
        http_thread = threading.Thread(target=server.serve_forever, daemon=True)
        http_thread.start()
        stream.start()
        try:
            deadline = time.monotonic() + 3.0
            while not state.connected and time.monotonic() < deadline:
                time.sleep(0.05)
            self.assertTrue(state.connected)

            self.broker.publish_event(
                {
                    "event": "risk",
                    "seq": 1,
                    "ts": 1700000002000,
                    "data": {"type": "order_rejected", "reason": "limit"},
                }
            )
            self.broker.publish_event(
                {
                    "event": "risk",
                    "seq": 0,
                    "ts": 1700000002001,
                    "data": {"type": "subscriber_lag", "dropped_events": 4},
                }
            )
            self.broker.publish_event(
                {
                    "event": "connection",
                    "seq": 2,
                    "ts": 1700000002002,
                    "data": {"connected": False, "code": 1100},
                }
            )
            self.broker.publish_event(
                {
                    "event": "order_status",
                    "seq": 3,
                    "ts": 1700000002003,
                    "data": {"status": "Submitted", "action": "BUY"},
                }
            )

            time.sleep(0.15)
            with urlopen(f"http://127.0.0.1:{port}/healthz", timeout=2) as resp:
                self.assertEqual(resp.status, 200)
                self.assertEqual(json.loads(resp.read().decode("utf-8")), {"ok": True})

            with urlopen(f"http://127.0.0.1:{port}/metrics", timeout=2) as resp:
                self.assertEqual(resp.status, 200)
                self.assertIn("text/plain", resp.headers.get("Content-Type", ""))
                body = resp.read().decode("utf-8")

            metrics = parse_metrics(body)
            self.assertEqual(metrics[("t1x_broker_event_stream_connected", frozenset())], 1.0)
            self.assertEqual(
                metrics[("t1x_broker_subscriber_lag_dropped_events_total", frozenset())],
                4.0,
            )
            self.assertEqual(
                metrics[("t1x_broker_risk_events_total", frozenset({("type", "order_rejected")}))],
                1.0,
            )
            self.assertEqual(
                metrics[(
                    "t1x_broker_connection_events_total",
                    frozenset({("connected", "false"), ("code", "1100")}),
                )],
                1.0,
            )
            self.assertEqual(
                metrics[(
                    "t1x_broker_order_status_events_total",
                    frozenset({("status", "Submitted"), ("action", "BUY")}),
                )],
                1.0,
            )

            with self.assertRaises(HTTPError) as ctx:
                urlopen(f"http://127.0.0.1:{port}/missing", timeout=2)
            self.assertEqual(ctx.exception.code, 404)
            ctx.exception.close()
        finally:
            stream.stop()
            server.shutdown()
            server.server_close()

    def test_empty_refresh_cooldown_and_scrape_error(self) -> None:
        self.broker.account_response = {}
        self.broker.pnl_response = {
            "account": "DU123456",
            "account_pnl": None,
            "positions": [],
            "kill_switch_tripped": False,
        }
        cfg = exporter.ExporterConfig(
            socket_path=self.socket_path,
            empty_refresh_cooldown_seconds=60.0,
            enable_event_stream=False,
        )
        exp = exporter.BrokerExporter(cfg)
        exp.collect()
        exp.collect()
        cmds = [req["cmd"] for req in self.broker.commands_seen]
        self.assertEqual(cmds.count("account"), 1)
        self.assertEqual(cmds.count("pnl"), 1)

        self.broker.fail_health = True
        metrics = parse_metrics(exp.collect())
        self.assertEqual(metrics[("t1x_exporter_scrape_success", frozenset())], 0.0)
        self.assertEqual(
            metrics[("t1x_exporter_scrape_errors_total", frozenset({("command", "health")}))],
            1.0,
        )

    def test_label_escaping_and_non_finite_values(self) -> None:
        reg = exporter.MetricsRegistry()
        reg.gauge("t1x_test", "help", float("nan"))
        reg.gauge("t1x_test", "help", float("inf"))
        reg.gauge("t1x_test", "help", 1.5, {"label": 'a"b\\c\nd'})
        rendered = reg.render()
        self.assertIn('t1x_test{label="a\\"b\\\\c\\nd"} 1.5', rendered)
        parsed = parse_metrics(rendered)
        self.assertEqual(
            parsed[("t1x_test", frozenset({("label", 'a"b\\c\nd')}))],
            1.5,
        )

    def test_dashboard_and_alerts_match_exported_metrics(self) -> None:
        cfg = exporter.ExporterConfig(
            socket_path=self.socket_path,
            enable_event_stream=False,
        )
        state = exporter.EventStreamState()
        state.record_event({"event": "risk", "data": {"type": "order_rejected"}})
        state.record_event({"event": "connection", "data": {"connected": True, "code": 1102}})
        state.record_event({"event": "order_status", "data": {"status": "Filled", "action": "BUY"}})
        exp = exporter.BrokerExporter(cfg, state)
        exported_text = exp.collect()
        exported_names = {
            name for name, _labels in parse_metrics(exported_text)
        }
        # Populate error metric name too.
        self.broker.fail_health = True
        exported_names |= {
            name for name, _labels in parse_metrics(exp.collect())
        }
        # Optional position realized_pnl is omitted above because fixture had null.
        exported_names.add("t1x_broker_position_realized_pnl")

        dashboard_path = (
            MONITORING_ROOT / "grafana" / "dashboards" / "t1x-broker-overview.json"
        )
        dashboard = json.loads(dashboard_path.read_text(encoding="utf-8"))
        seen_ids: set[int] = set()
        occupied: list[tuple[int, int, int, int, int]] = []
        referenced_metrics: set[str] = set()
        metric_re = re.compile(r"\bt1x_[a-z0-9_]+\b")

        for panel in dashboard["panels"]:
            pid = panel["id"]
            self.assertNotIn(pid, seen_ids, f"duplicate panel id {pid}")
            seen_ids.add(pid)
            gp = panel["gridPos"]
            x, y, w, h = gp["x"], gp["y"], gp["w"], gp["h"]
            self.assertGreaterEqual(x, 0)
            self.assertGreater(w, 0)
            self.assertLessEqual(x + w, 24, f"panel {pid} exceeds 24 columns")
            for ox, oy, ow, oh, opid in occupied:
                overlap = (x < ox + ow and x + w > ox and y < oy + oh and y + h > oy)
                self.assertFalse(overlap, f"panel {pid} overlaps panel {opid}")
            occupied.append((x, y, w, h, pid))
            for target in panel.get("targets", []):
                expr = target.get("expr", "")
                referenced_metrics.update(metric_re.findall(expr))

        alerts_path = MONITORING_ROOT / "prometheus" / "alerts.yml"
        alerts_lines = alerts_path.read_text(encoding="utf-8").splitlines()
        in_expr = False
        expr_indent = 0
        for line in alerts_lines:
            stripped = line.lstrip()
            indent = len(line) - len(stripped)
            if in_expr:
                if stripped and indent <= expr_indent:
                    in_expr = False
                else:
                    referenced_metrics.update(metric_re.findall(stripped))
                    continue
            if stripped.startswith("expr:"):
                rest = stripped[len("expr:"):].strip()
                if rest in {">", "|", ">-", "|-"}:
                    in_expr = True
                    expr_indent = indent
                else:
                    referenced_metrics.update(metric_re.findall(rest))

        missing = sorted(
            m for m in (referenced_metrics - exported_names)
            if not m.startswith("t1x_recorder_")
        )
        self.assertEqual(missing, [], f"metrics referenced but not exported: {missing}")


if __name__ == "__main__":
    unittest.main()
