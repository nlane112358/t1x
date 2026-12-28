#!/usr/bin/env python3
"""Zero-dependency Prometheus exporter for the t1x IBKR broker Unix socket API."""

from __future__ import annotations

from collections import defaultdict
from dataclasses import dataclass
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import logging
import math
import os
import signal
import socket
import threading
import time
from typing import Any
from urllib.parse import urlsplit

LOGGER = logging.getLogger("t1x_broker_exporter")

TERMINAL_ORDER_STATUSES = frozenset({"Filled", "Cancelled", "ApiCancelled", "Inactive"})
SUBSCRIBED_TOPICS = (
    "order_status",
    "execution",
    "commission",
    "risk",
    "connection",
    "pnl",
    "account",
    "position",
)
MAX_IPC_RESPONSE_BYTES = 16 * 1024 * 1024


class IpcError(RuntimeError):
    """Raised when an IPC call to the broker socket fails."""


@dataclass(frozen=True)
class ExporterConfig:
    socket_path: str = "/run/ibkrd/ibkrd.sock"
    host: str = "0.0.0.0"
    port: int = 9108
    ipc_timeout_seconds: float = 3.0
    empty_refresh_cooldown_seconds: float = 30.0
    enable_event_stream: bool = True
    log_level: str = "INFO"

    @classmethod
    def from_env(cls) -> ExporterConfig:
        raw_enable = os.getenv("ENABLE_EVENT_STREAM", "true").strip().lower()
        enable_event_stream = raw_enable not in {"0", "false", "no", "off"}
        return cls(
            socket_path=os.getenv("IBKRD_SOCKET", "/run/ibkrd/ibkrd.sock"),
            host=os.getenv("EXPORTER_HOST", "0.0.0.0"),
            port=int(os.getenv("EXPORTER_PORT", "9108")),
            ipc_timeout_seconds=float(os.getenv("IPC_TIMEOUT_SECONDS", "3.0")),
            empty_refresh_cooldown_seconds=float(
                os.getenv("EMPTY_REFRESH_COOLDOWN_SECONDS", "30.0")
            ),
            enable_event_stream=enable_event_stream,
            log_level=os.getenv("LOG_LEVEL", "INFO").upper(),
        )


def _escape_label(value: Any) -> str:
    text = str(value)
    return text.replace("\\", "\\\\").replace("\n", "\\n").replace('"', '\\"')


def _format_number(value: Any) -> str | None:
    if isinstance(value, bool):
        return "1" if value else "0"
    if isinstance(value, int):
        return str(value)
    if isinstance(value, float):
        if not math.isfinite(value):
            return None
        if value == 0.0:
            return "0"
        return repr(value)
    return None


def _is_number(value: Any) -> bool:
    return isinstance(value, (int, float)) and not isinstance(value, bool) and math.isfinite(value)


class MetricsRegistry:
    """Minimal Prometheus text exposition format 0.0.4 builder."""

    def __init__(self) -> None:
        self._families: list[tuple[str, str, str, list[tuple[dict[str, str] | None, str]]]] = []
        self._index: dict[str, int] = {}

    def _get_samples(
        self, name: str, metric_type: str, help_text: str
    ) -> list[tuple[dict[str, str] | None, str]]:
        idx = self._index.get(name)
        if idx is None:
            idx = len(self._families)
            self._index[name] = idx
            self._families.append((name, metric_type, help_text, []))
        return self._families[idx][3]

    def add(
        self,
        name: str,
        metric_type: str,
        help_text: str,
        value: Any,
        labels: dict[str, Any] | None = None,
    ) -> None:
        formatted = _format_number(value)
        if formatted is None:
            return
        str_labels = (
            {k: str(v) for k, v in labels.items()} if labels else None
        )
        self._get_samples(name, metric_type, help_text).append((str_labels, formatted))

    def gauge(
        self, name: str, help_text: str, value: Any, labels: dict[str, Any] | None = None
    ) -> None:
        self.add(name, "gauge", help_text, value, labels)

    def counter(
        self, name: str, help_text: str, value: Any, labels: dict[str, Any] | None = None
    ) -> None:
        self.add(name, "counter", help_text, value, labels)

    def render(self) -> str:
        lines: list[str] = []
        for name, metric_type, help_text, samples in self._families:
            if not samples:
                continue
            lines.append(f"# HELP {name} {help_text}")
            lines.append(f"# TYPE {name} {metric_type}")
            for labels, value in samples:
                if labels:
                    rendered_labels = ",".join(
                        f'{k}="{_escape_label(v)}"' for k, v in sorted(labels.items())
                    )
                    lines.append(f"{name}{{{rendered_labels}}} {value}")
                else:
                    lines.append(f"{name} {value}")
        lines.append("")
        return "\n".join(lines)


def _read_line(sock: socket.socket, buf: bytearray, max_bytes: int = MAX_IPC_RESPONSE_BYTES) -> str:
    while True:
        newline_idx = buf.find(b"\n")
        if newline_idx != -1:
            raw = bytes(buf[:newline_idx])
            del buf[: newline_idx + 1]
            return raw.decode("utf-8", errors="replace")
        if len(buf) >= max_bytes:
            raise IpcError("IPC response exceeded maximum buffer size")
        chunk = sock.recv(65536)
        if not chunk:
            raise IpcError("broker closed IPC connection")
        buf.extend(chunk)


def ipc_request(socket_path: str, payload: dict[str, Any], timeout_seconds: float) -> Any:
    """Send one NDJSON request over the broker Unix socket and return response data."""
    encoded = (json.dumps(payload, separators=(",", ":")) + "\n").encode("utf-8")
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as sock:
        sock.settimeout(timeout_seconds)
        try:
            sock.connect(socket_path)
            sock.sendall(encoded)
            line = _read_line(sock, bytearray())
        except OSError as exc:
            raise IpcError(f"IPC transport error: {exc}") from exc

    try:
        resp = json.loads(line)
    except json.JSONDecodeError as exc:
        raise IpcError(f"invalid JSON from broker: {exc}") from exc

    if not isinstance(resp, dict):
        raise IpcError("broker response was not a JSON object")
    if resp.get("ok") is not True:
        raise IpcError(str(resp.get("error") or "broker returned error"))
    return resp.get("data")


class EventStreamState:
    """Thread-safe counters populated by the broker push event subscription."""

    def __init__(self) -> None:
        self._lock = threading.Lock()
        self.connected = False
        self.reconnects = 0
        self.events_by_topic: dict[str, int] = defaultdict(int)
        self.risk_events_by_type: dict[str, int] = defaultdict(int)
        self.connection_events: dict[tuple[str, str], int] = defaultdict(int)
        self.order_status_events: dict[tuple[str, str], int] = defaultdict(int)
        self.subscriber_lag_dropped_events = 0

    def set_connected(self, connected: bool) -> None:
        with self._lock:
            self.connected = connected

    def record_reconnect(self) -> None:
        with self._lock:
            self.reconnects += 1

    def record_event(self, event: dict[str, Any]) -> None:
        topic = str(event.get("event") or "unknown")
        data = event.get("data")
        if not isinstance(data, dict):
            data = {}

        with self._lock:
            self.events_by_topic[topic] += 1
            if topic == "risk":
                risk_type = str(data.get("type") or "unknown")
                self.risk_events_by_type[risk_type] += 1
                if risk_type == "subscriber_lag":
                    dropped = data.get("dropped_events", 0)
                    if _is_number(dropped) and dropped > 0:
                        self.subscriber_lag_dropped_events += int(dropped)
            elif topic == "connection":
                conn_val = "true" if data.get("connected") is True else "false"
                code_val = data.get("code")
                if isinstance(code_val, int) and not isinstance(code_val, bool):
                    code_str = str(code_val)
                else:
                    code_str = "none"
                self.connection_events[(conn_val, code_str)] += 1
            elif topic == "order_status":
                status = str(data.get("status") or "unknown")
                action = str(data.get("action") or "unknown")
                self.order_status_events[(status, action)] += 1

    def export(self, reg: MetricsRegistry) -> None:
        with self._lock:
            reg.gauge(
                "t1x_broker_event_stream_connected",
                "Whether the exporter push event subscription stream is connected (1=yes, 0=no).",
                self.connected,
            )
            reg.counter(
                "t1x_broker_event_stream_reconnects_total",
                "Total number of broker push event stream reconnect attempts.",
                self.reconnects,
            )
            reg.counter(
                "t1x_broker_subscriber_lag_dropped_events_total",
                "Total events dropped due to subscriber_lag reported by the broker.",
                self.subscriber_lag_dropped_events,
            )
            for topic, count in sorted(self.events_by_topic.items()):
                reg.counter(
                    "t1x_broker_events_total",
                    "Total push events received from the broker subscribe stream.",
                    count,
                    {"topic": topic},
                )
            for risk_type, count in sorted(self.risk_events_by_type.items()):
                reg.counter(
                    "t1x_broker_risk_events_total",
                    "Total risk events received from the broker subscribe stream.",
                    count,
                    {"type": risk_type},
                )
            for (connected, code), count in sorted(self.connection_events.items()):
                reg.counter(
                    "t1x_broker_connection_events_total",
                    "Total IBKR connection state events received from the broker.",
                    count,
                    {"connected": connected, "code": code},
                )
            for (status, action), count in sorted(self.order_status_events.items()):
                reg.counter(
                    "t1x_broker_order_status_events_total",
                    "Total order_status push events received from the broker.",
                    count,
                    {"status": status, "action": action},
                )


class EventStreamClient:
    """Maintains a background NDJSON subscribe connection to the broker."""

    def __init__(self, config: ExporterConfig, state: EventStreamState) -> None:
        self._config = config
        self._state = state
        self._stop_event = threading.Event()
        self._socket_lock = threading.Lock()
        self._active_socket: socket.socket | None = None
        self._thread: threading.Thread | None = None

    def start(self) -> None:
        if not self._config.enable_event_stream:
            LOGGER.info("event stream subscription disabled via ENABLE_EVENT_STREAM")
            return
        if self._thread is not None:
            return
        self._thread = threading.Thread(
            target=self._run, name="broker-event-stream", daemon=True
        )
        self._thread.start()

    def stop(self) -> None:
        self._stop_event.set()
        with self._socket_lock:
            sock = self._active_socket
            if sock is not None:
                try:
                    sock.shutdown(socket.SHUT_RDWR)
                except OSError:
                    pass
                try:
                    sock.close()
                except OSError:
                    pass
                self._active_socket = None
        if self._thread is not None:
            self._thread.join(timeout=3.0)
            self._thread = None

    def _run(self) -> None:
        backoff = 1.0
        subscribe_line = (
            json.dumps(
                {"cmd": "subscribe", "topics": list(SUBSCRIBED_TOPICS)},
                separators=(",", ":"),
            )
            + "\n"
        ).encode("utf-8")

        while not self._stop_event.is_set():
            sock: socket.socket | None = None
            try:
                sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                sock.settimeout(self._config.ipc_timeout_seconds)
                with self._socket_lock:
                    if self._stop_event.is_set():
                        sock.close()
                        return
                    self._active_socket = sock

                sock.connect(self._config.socket_path)
                sock.sendall(subscribe_line)
                buf = bytearray()
                ack_line = _read_line(sock, buf)
                ack = json.loads(ack_line)
                if not isinstance(ack, dict) or ack.get("ok") is not True:
                    raise IpcError(f"subscribe rejected: {ack}")

                # Poll read timeouts so stop_event exits promptly when idle.
                sock.settimeout(2.0)
                self._state.set_connected(True)
                backoff = 1.0
                LOGGER.info(
                    "subscribed to broker event stream socket=%s topics=%s",
                    self._config.socket_path,
                    ",".join(SUBSCRIBED_TOPICS),
                )

                while not self._stop_event.is_set():
                    try:
                        line = _read_line(sock, buf)
                    except socket.timeout:
                        continue
                    if not line.strip():
                        continue
                    try:
                        event = json.loads(line)
                    except json.JSONDecodeError as exc:
                        LOGGER.warning("ignoring malformed event JSON: %s", exc)
                        continue
                    if isinstance(event, dict) and "event" in event:
                        self._state.record_event(event)
            except (OSError, IpcError, json.JSONDecodeError) as exc:
                if not self._stop_event.is_set():
                    LOGGER.warning("broker event stream disconnected: %s (retry_in=%.1fs)", exc, backoff)
            finally:
                self._state.set_connected(False)
                with self._socket_lock:
                    if self._active_socket is sock:
                        self._active_socket = None
                if sock is not None:
                    try:
                        sock.close()
                    except OSError:
                        pass

            if not self._stop_event.is_set():
                self._state.record_reconnect()
                self._stop_event.wait(backoff)
                backoff = min(backoff * 2.0, 30.0)


class BrokerExporter:
    """Scrapes cached broker state over Unix domain socket and formats Prometheus metrics."""

    def __init__(
        self,
        config: ExporterConfig,
        event_state: EventStreamState | None = None,
    ) -> None:
        self._config = config
        self._event_state = event_state if event_state is not None else EventStreamState()
        self._scrape_lock = threading.Lock()
        self._scrape_errors: dict[str, int] = defaultdict(int)
        self._last_account_probe = -math.inf
        self._last_pnl_probe = -math.inf
        self._pnl_has_data = False

    def _call(self, cmd_name: str, payload: dict[str, Any]) -> tuple[bool, Any]:
        try:
            data = ipc_request(
                self._config.socket_path,
                payload,
                self._config.ipc_timeout_seconds,
            )
            return True, data
        except IpcError as exc:
            self._scrape_errors[cmd_name] += 1
            LOGGER.warning("broker IPC command %s failed: %s", cmd_name, exc)
            return False, None

    def collect(self) -> str:
        with self._scrape_lock:
            start = time.monotonic()
            reg = MetricsRegistry()
            reg.gauge(
                "t1x_exporter_up",
                "Whether the t1x broker Prometheus exporter process is up.",
                1,
            )

            health_ok, health = self._call("health", {"cmd": "health"})
            reg.gauge(
                "t1x_exporter_scrape_success",
                "Whether the last broker IPC health scrape succeeded (1=yes, 0=no).",
                health_ok,
            )

            if health_ok and isinstance(health, dict):
                self._emit_health(reg, health)
                connected = health.get("connected") is True
                account_count = health.get("account_count", 0)
                if not isinstance(account_count, int) or isinstance(account_count, bool):
                    account_count = 0

                pos_ok, positions = self._call("positions", {"cmd": "positions"})
                if pos_ok and isinstance(positions, list):
                    self._emit_positions(reg, positions)

                orders_ok, orders = self._call(
                    "open_orders", {"cmd": "open_orders", "refresh": False}
                )
                if orders_ok and isinstance(orders, list):
                    self._emit_orders(reg, orders)

                execs_ok, executions = self._call(
                    "executions", {"cmd": "executions", "refresh": False}
                )
                if execs_ok and isinstance(executions, list):
                    self._emit_executions(reg, executions)

                now = time.monotonic()
                cooldown = self._config.empty_refresh_cooldown_seconds

                if account_count > 0 or (
                    connected and (now - self._last_account_probe) >= cooldown
                ):
                    if account_count == 0:
                        self._last_account_probe = now
                    acct_ok, accounts = self._call(
                        "account", {"cmd": "account", "refresh": False}
                    )
                    if acct_ok and isinstance(accounts, dict):
                        self._emit_accounts(reg, accounts)

                if self._pnl_has_data or (
                    connected and (now - self._last_pnl_probe) >= cooldown
                ):
                    pnl_ok, pnl = self._call("pnl", {"cmd": "pnl", "refresh": False})
                    if pnl_ok and isinstance(pnl, dict):
                        has_acct_pnl = isinstance(pnl.get("account_pnl"), dict)
                        has_pos_pnl = bool(pnl.get("positions"))
                        self._pnl_has_data = has_acct_pnl or has_pos_pnl
                        if not self._pnl_has_data:
                            self._last_pnl_probe = now
                        self._emit_pnl(reg, pnl)
                    else:
                        self._pnl_has_data = False
                        self._last_pnl_probe = now

            self._event_state.export(reg)

            for cmd_name, count in sorted(self._scrape_errors.items()):
                reg.counter(
                    "t1x_exporter_scrape_errors_total",
                    "Total broker IPC scrape errors grouped by command.",
                    count,
                    {"command": cmd_name},
                )

            duration = max(0.0, time.monotonic() - start)
            reg.gauge(
                "t1x_exporter_scrape_duration_seconds",
                "Wall-clock duration of the latest broker IPC scrape in seconds.",
                duration,
            )
            return reg.render()

    @staticmethod
    def _emit_health(reg: MetricsRegistry, health: dict[str, Any]) -> None:
        reg.gauge(
            "t1x_broker_connected",
            "Whether the broker daemon is connected to IB Gateway (1=yes, 0=no).",
            health.get("connected") is True,
        )
        reg.gauge(
            "t1x_broker_server_version",
            "Connected IB Gateway server protocol version.",
            health.get("server_version"),
        )
        reg.gauge(
            "t1x_broker_next_order_id",
            "Next valid TWS order ID tracked by the broker daemon.",
            health.get("next_order_id"),
        )
        reg.gauge(
            "t1x_broker_position_count",
            "Number of non-zero cached portfolio positions in broker memory.",
            health.get("position_count"),
        )
        reg.gauge(
            "t1x_broker_account_count",
            "Number of cached accounts in broker memory.",
            health.get("account_count"),
        )
        reg.gauge(
            "t1x_broker_open_order_count",
            "Number of cached order records in broker memory (including terminal records).",
            health.get("open_order_count"),
        )
        reg.gauge(
            "t1x_broker_execution_count",
            "Number of cached execution records in broker memory.",
            health.get("execution_count"),
        )
        reg.gauge(
            "t1x_broker_subscriber_count",
            "Number of active IPC event stream subscribers connected to the broker.",
            health.get("subscriber_count"),
        )
        last_error = health.get("last_error")
        reg.gauge(
            "t1x_broker_has_last_error",
            "Whether the broker daemon currently reports a non-empty last_error (1=yes, 0=no).",
            bool(last_error),
        )

        risk = health.get("risk")
        if isinstance(risk, dict):
            reg.gauge(
                "t1x_broker_risk_trading_enabled",
                "Whether live order submission is enabled in broker risk gate (1=yes, 0=no).",
                risk.get("trading_enabled") is True,
            )
            reg.gauge(
                "t1x_broker_risk_allow_trading",
                "Whether ALLOW_TRADING is enabled in broker config (1=yes, 0=no).",
                risk.get("allow_trading") is True,
            )
            reg.gauge(
                "t1x_broker_risk_read_only_api",
                "Whether READ_ONLY_API is enabled in broker config (1=yes, 0=no).",
                risk.get("read_only_api") is True,
            )
            reg.gauge(
                "t1x_broker_risk_kill_switch_tripped",
                "Whether the broker daily drawdown kill-switch is tripped (1=yes, 0=no).",
                risk.get("kill_switch_tripped") is True,
            )
            reg.gauge(
                "t1x_broker_risk_last_daily_pnl",
                "Last daily PnL value evaluated by the broker risk engine.",
                risk.get("last_daily_pnl"),
            )
            reg.gauge(
                "t1x_broker_risk_last_net_liquidation",
                "Last NetLiquidation value evaluated by the broker risk engine.",
                risk.get("last_net_liquidation"),
            )
            reg.gauge(
                "t1x_broker_risk_max_order_notional",
                "Configured maximum order notional risk limit.",
                risk.get("max_order_notional"),
            )
            reg.gauge(
                "t1x_broker_risk_max_position_size",
                "Configured maximum position size risk limit.",
                risk.get("max_position_size"),
            )
            reg.gauge(
                "t1x_broker_risk_max_daily_drawdown",
                "Configured absolute daily drawdown kill-switch limit (0 disables).",
                risk.get("max_daily_drawdown"),
            )
            reg.gauge(
                "t1x_broker_risk_max_daily_drawdown_pct",
                "Configured fractional daily drawdown kill-switch limit (0 disables).",
                risk.get("max_daily_drawdown_pct"),
            )
            allowlist = risk.get("symbol_allowlist")
            reg.gauge(
                "t1x_broker_risk_symbol_allowlist_size",
                "Number of symbols in RISK_SYMBOL_ALLOWLIST (0 means unrestricted).",
                len(allowlist) if isinstance(allowlist, list) else 0,
            )
            reg.gauge(
                "t1x_broker_risk_tracked_client_order_ids",
                "Number of client_order_id values tracked for idempotency by the risk engine.",
                risk.get("tracked_client_order_ids"),
            )

        pacing = health.get("pacing")
        if isinstance(pacing, dict):
            reg.gauge(
                "t1x_broker_pacing_messages_last_1s",
                "Outbound TWS API messages sent in the last 1 second.",
                pacing.get("messages_last_1s"),
            )
            reg.gauge(
                "t1x_broker_pacing_max_messages_per_1s",
                "Configured maximum outbound TWS API messages per second.",
                pacing.get("max_messages_per_1s"),
            )
            reg.gauge(
                "t1x_broker_pacing_historical_last_10m",
                "Historical data requests sent in the last 10 minutes.",
                pacing.get("historical_last_10m"),
            )
            reg.gauge(
                "t1x_broker_pacing_max_historical_per_10m",
                "Configured maximum historical data requests per 10 minutes.",
                pacing.get("max_historical_per_10m"),
            )
            reg.gauge(
                "t1x_broker_pacing_active_mkt_data_lines",
                "Currently active streaming market data lines.",
                pacing.get("active_mkt_data_lines"),
            )
            reg.gauge(
                "t1x_broker_pacing_max_mkt_data_lines",
                "Configured maximum streaming market data lines.",
                pacing.get("max_mkt_data_lines"),
            )
            reg.gauge(
                "t1x_broker_pacing_active_tick_by_tick_lines",
                "Currently active tick-by-tick market data lines.",
                pacing.get("active_tick_by_tick_lines"),
            )
            reg.gauge(
                "t1x_broker_pacing_max_tick_by_tick_lines",
                "Configured maximum tick-by-tick market data lines.",
                pacing.get("max_tick_by_tick_lines"),
            )
            reg.gauge(
                "t1x_broker_pacing_active_bar_streams",
                "Currently active streaming historical bar subscriptions.",
                pacing.get("active_bar_streams"),
            )
            reg.counter(
                "t1x_broker_pacing_violations_total",
                "Total IBKR pacing violations (error code 162) recorded by the broker.",
                pacing.get("violations"),
            )
            cooldown_ms = pacing.get("cooldown_remaining_ms")
            if _is_number(cooldown_ms):
                reg.gauge(
                    "t1x_broker_pacing_cooldown_remaining_seconds",
                    "Remaining pacing cooldown duration in seconds.",
                    max(0.0, float(cooldown_ms) / 1000.0),
                )

    @staticmethod
    def _emit_accounts(reg: MetricsRegistry, accounts: dict[str, Any]) -> None:
        fields = (
            ("net_liquidation", "t1x_broker_account_net_liquidation", "Account net liquidation value."),
            ("buying_power", "t1x_broker_account_buying_power", "Account buying power."),
            ("available_funds", "t1x_broker_account_available_funds", "Account available funds."),
            ("init_margin_req", "t1x_broker_account_init_margin_req", "Account initial margin requirement."),
            ("maint_margin_req", "t1x_broker_account_maint_margin_req", "Account maintenance margin requirement."),
            ("excess_liquidity", "t1x_broker_account_excess_liquidity", "Account excess liquidity."),
            ("gross_position_value", "t1x_broker_account_gross_position_value", "Account gross position value."),
            ("total_cash_value", "t1x_broker_account_total_cash_value", "Account total cash value."),
        )
        for account_key, summary in sorted(accounts.items()):
            if not isinstance(summary, dict):
                continue
            account = str(summary.get("account") or account_key)
            base_currency = str(summary.get("base_currency") or "unknown")
            labels = {"account": account, "base_currency": base_currency}
            for src_key, metric_name, help_text in fields:
                reg.gauge(metric_name, help_text, summary.get(src_key), labels)

            cash_by_ccy = summary.get("cash_by_currency")
            if isinstance(cash_by_ccy, dict):
                for ccy, amount in sorted(cash_by_ccy.items()):
                    reg.gauge(
                        "t1x_broker_account_cash_by_currency",
                        "Account cash balance broken down by currency.",
                        amount,
                        {"account": account, "currency": str(ccy)},
                    )

            updated_ms = summary.get("updated_at_ms")
            if _is_number(updated_ms) and updated_ms > 0:
                reg.gauge(
                    "t1x_broker_account_updated_timestamp_seconds",
                    "Unix timestamp when account summary was last updated.",
                    float(updated_ms) / 1000.0,
                    labels,
                )

    @staticmethod
    def _emit_pnl(reg: MetricsRegistry, pnl: dict[str, Any]) -> None:
        acct_pnl = pnl.get("account_pnl")
        if not isinstance(acct_pnl, dict):
            return
        account = str(acct_pnl.get("account") or pnl.get("account") or "unknown")
        labels = {"account": account}
        reg.gauge(
            "t1x_broker_account_daily_pnl",
            "Account daily PnL reported by IB Gateway.",
            acct_pnl.get("daily_pnl"),
            labels,
        )
        reg.gauge(
            "t1x_broker_account_unrealized_pnl",
            "Account unrealized PnL reported by IB Gateway.",
            acct_pnl.get("unrealized_pnl"),
            labels,
        )
        reg.gauge(
            "t1x_broker_account_realized_pnl",
            "Account realized PnL reported by IB Gateway.",
            acct_pnl.get("realized_pnl"),
            labels,
        )
        updated_ms = acct_pnl.get("updated_at_ms")
        if _is_number(updated_ms) and updated_ms > 0:
            reg.gauge(
                "t1x_broker_account_pnl_updated_timestamp_seconds",
                "Unix timestamp when account PnL was last updated.",
                float(updated_ms) / 1000.0,
                labels,
            )

    @staticmethod
    def _emit_positions(reg: MetricsRegistry, positions: list[Any]) -> None:
        for pos in positions:
            if not isinstance(pos, dict):
                continue
            labels = {
                "account": str(pos.get("account") or "unknown"),
                "con_id": str(pos.get("con_id") or 0),
                "symbol": str(pos.get("symbol") or "unknown"),
                "sec_type": str(pos.get("sec_type") or "unknown"),
                "exchange": str(pos.get("exchange") or "unknown"),
                "currency": str(pos.get("currency") or "unknown"),
            }
            reg.gauge(
                "t1x_broker_position_quantity",
                "Current live position quantity.",
                pos.get("position"),
                labels,
            )
            reg.gauge(
                "t1x_broker_position_avg_cost",
                "Average cost per unit for the position.",
                pos.get("avg_cost"),
                labels,
            )
            reg.gauge(
                "t1x_broker_position_market_value",
                "Current market value of the position.",
                pos.get("market_value"),
                labels,
            )
            reg.gauge(
                "t1x_broker_position_daily_pnl",
                "Daily PnL of the position.",
                pos.get("daily_pnl"),
                labels,
            )
            reg.gauge(
                "t1x_broker_position_unrealized_pnl",
                "Unrealized PnL of the position.",
                pos.get("unrealized_pnl"),
                labels,
            )
            reg.gauge(
                "t1x_broker_position_realized_pnl",
                "Realized PnL of the position.",
                pos.get("realized_pnl"),
                labels,
            )

    @staticmethod
    def _emit_orders(reg: MetricsRegistry, orders: list[Any]) -> None:
        working = 0
        by_status: dict[str, int] = defaultdict(int)
        working_by_symbol: dict[tuple[str, str, str], int] = defaultdict(int)

        for order in orders:
            if not isinstance(order, dict):
                continue
            status = str(order.get("status") or "unknown")
            by_status[status] += 1
            if status not in TERMINAL_ORDER_STATUSES:
                working += 1
                contract = order.get("contract")
                symbol = (
                    str(contract.get("symbol") or "unknown")
                    if isinstance(contract, dict)
                    else "unknown"
                )
                action = str(order.get("action") or "unknown")
                order_type = str(order.get("order_type") or "unknown")
                working_by_symbol[(symbol, action, order_type)] += 1

        reg.gauge(
            "t1x_broker_orders_working",
            "Number of non-terminal (working) orders cached by the broker.",
            working,
        )
        for status, count in sorted(by_status.items()):
            reg.gauge(
                "t1x_broker_orders_by_status",
                "Number of cached order records grouped by status.",
                count,
                {"status": status},
            )
        for (symbol, action, order_type), count in sorted(working_by_symbol.items()):
            reg.gauge(
                "t1x_broker_orders_working_by_symbol",
                "Number of non-terminal orders grouped by symbol, action, and order type.",
                count,
                {"symbol": symbol, "action": action, "order_type": order_type},
            )

    @staticmethod
    def _emit_executions(reg: MetricsRegistry, executions: list[Any]) -> None:
        reg.gauge(
            "t1x_broker_executions_cached",
            "Number of execution records cached in broker memory.",
            len(executions),
        )
        by_symbol: dict[tuple[str, str], int] = defaultdict(int)
        shares_by_symbol: dict[tuple[str, str], float] = defaultdict(float)
        commission_by_ccy: dict[str, float] = defaultdict(float)
        realized_by_ccy: dict[str, float] = defaultdict(float)

        for exe in executions:
            if not isinstance(exe, dict):
                continue
            contract = exe.get("contract")
            contract_ccy = "unknown"
            symbol = "unknown"
            if isinstance(contract, dict):
                symbol = str(contract.get("symbol") or "unknown")
                contract_ccy = str(contract.get("currency") or "unknown")
            side = str(exe.get("side") or "unknown")
            key = (symbol, side)
            by_symbol[key] += 1

            shares = exe.get("shares")
            if _is_number(shares):
                shares_by_symbol[key] += float(shares)

            comm_ccy = str(exe.get("commission_currency") or contract_ccy or "unknown")
            commission = exe.get("commission")
            if _is_number(commission):
                commission_by_ccy[comm_ccy] += float(commission)

            realized = exe.get("realized_pnl")
            if _is_number(realized):
                realized_by_ccy[comm_ccy] += float(realized)

        for (symbol, side), count in sorted(by_symbol.items()):
            reg.gauge(
                "t1x_broker_executions_by_symbol",
                "Cached execution count grouped by symbol and side.",
                count,
                {"symbol": symbol, "side": side},
            )
            reg.gauge(
                "t1x_broker_execution_shares_by_symbol",
                "Total executed shares in cached executions grouped by symbol and side.",
                shares_by_symbol[(symbol, side)],
                {"symbol": symbol, "side": side},
            )
        for ccy, total in sorted(commission_by_ccy.items()):
            reg.gauge(
                "t1x_broker_execution_commission_sum",
                "Sum of commissions across cached executions grouped by currency.",
                total,
                {"currency": ccy},
            )
        for ccy, total in sorted(realized_by_ccy.items()):
            reg.gauge(
                "t1x_broker_execution_realized_pnl_sum",
                "Sum of realized PnL across cached executions grouped by currency.",
                total,
                {"currency": ccy},
            )


def make_handler(exporter: BrokerExporter) -> type[BaseHTTPRequestHandler]:
    class ExporterHandler(BaseHTTPRequestHandler):
        def do_GET(self) -> None:  # noqa: N802
            path = urlsplit(self.path).path
            if path == "/healthz":
                body = b'{"ok":true}\n'
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
                return

            if path == "/metrics":
                body = exporter.collect().encode("utf-8")
                self.send_response(200)
                self.send_header("Content-Type", "text/plain; version=0.0.4; charset=utf-8")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
                return

            body = b"not found\n"
            self.send_response(404)
            self.send_header("Content-Type", "text/plain; charset=utf-8")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def log_message(self, format: str, *args: Any) -> None:
            LOGGER.debug("http %s - " + format, self.address_string(), *args)

    return ExporterHandler


def main() -> None:
    config = ExporterConfig.from_env()
    logging.basicConfig(
        level=getattr(logging, config.log_level, logging.INFO),
        format="%(asctime)s %(levelname)s %(name)s: %(message)s",
    )

    event_state = EventStreamState()
    event_client = EventStreamClient(config, event_state)
    exporter = BrokerExporter(config, event_state)

    server = ThreadingHTTPServer((config.host, config.port), make_handler(exporter))
    server.daemon_threads = True

    def _shutdown(signum: int, _frame: Any) -> None:
        LOGGER.info("received signal %s, shutting down", signum)
        threading.Thread(target=server.shutdown, daemon=True).start()

    signal.signal(signal.SIGTERM, _shutdown)
    signal.signal(signal.SIGINT, _shutdown)

    event_client.start()
    LOGGER.info(
        "t1x broker exporter listening on http://%s:%d/metrics (socket=%s)",
        config.host,
        config.port,
        config.socket_path,
    )
    try:
        server.serve_forever()
    finally:
        event_client.stop()
        server.server_close()


if __name__ == "__main__":
    main()
