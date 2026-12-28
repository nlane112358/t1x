#!/usr/bin/env python3
"""Persists t1x IBKR broker snapshots, orders, executions, and events to PostgreSQL (or SQLite)."""

from __future__ import annotations

from dataclasses import dataclass
from datetime import datetime, timedelta, timezone
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import logging
import math
import os
from pathlib import Path
import signal
import socket
import sqlite3
import threading
import time
from typing import Any
from urllib.parse import urlsplit

LOGGER = logging.getLogger("t1x_broker_recorder")

DEFAULT_TOPICS = ("order_status", "execution", "commission", "risk", "connection")
MAX_IPC_RESPONSE_BYTES = 16 * 1024 * 1024
DEFAULT_SCHEMA_PATH = str(Path(__file__).resolve().parents[1] / "db" / "init.sql")

SQLITE_SCHEMA_SQL = """
CREATE TABLE IF NOT EXISTS broker_snapshots (
    ts TEXT NOT NULL,
    connected INTEGER NOT NULL,
    server_version INTEGER,
    next_order_id INTEGER,
    default_account TEXT,
    position_count INTEGER NOT NULL DEFAULT 0,
    account_count INTEGER NOT NULL DEFAULT 0,
    open_order_count INTEGER NOT NULL DEFAULT 0,
    execution_count INTEGER NOT NULL DEFAULT 0,
    subscriber_count INTEGER NOT NULL DEFAULT 0,
    trading_enabled INTEGER,
    allow_trading INTEGER,
    read_only_api INTEGER,
    kill_switch_tripped INTEGER,
    kill_switch_reason TEXT,
    last_daily_pnl REAL,
    last_net_liquidation REAL,
    messages_last_1s INTEGER,
    historical_last_10m INTEGER,
    active_mkt_data_lines INTEGER,
    active_tick_by_tick_lines INTEGER,
    active_bar_streams INTEGER,
    pacing_violations INTEGER,
    cooldown_remaining_ms INTEGER,
    last_error TEXT
);

CREATE TABLE IF NOT EXISTS account_snapshots (
    ts TEXT NOT NULL,
    account TEXT NOT NULL,
    base_currency TEXT,
    net_liquidation REAL,
    buying_power REAL,
    available_funds REAL,
    init_margin_req REAL,
    maint_margin_req REAL,
    excess_liquidity REAL,
    gross_position_value REAL,
    total_cash_value REAL,
    cash_by_currency TEXT NOT NULL DEFAULT '{}',
    daily_pnl REAL,
    unrealized_pnl REAL,
    realized_pnl REAL,
    source_updated_at TEXT,
    PRIMARY KEY (ts, account)
);

CREATE TABLE IF NOT EXISTS position_snapshots (
    ts TEXT NOT NULL,
    account TEXT NOT NULL,
    con_id INTEGER NOT NULL,
    symbol TEXT NOT NULL,
    sec_type TEXT,
    exchange TEXT,
    currency TEXT,
    position REAL NOT NULL,
    avg_cost REAL,
    market_value REAL,
    daily_pnl REAL,
    unrealized_pnl REAL,
    realized_pnl REAL,
    PRIMARY KEY (ts, account, con_id)
);

CREATE TABLE IF NOT EXISTS orders (
    client_id INTEGER NOT NULL DEFAULT 0,
    order_id INTEGER NOT NULL,
    perm_id INTEGER,
    parent_id INTEGER,
    client_order_id TEXT,
    account TEXT,
    con_id INTEGER,
    symbol TEXT,
    sec_type TEXT,
    exchange TEXT,
    currency TEXT,
    action TEXT,
    order_type TEXT,
    total_quantity REAL,
    limit_price REAL,
    stop_price REAL,
    tif TEXT,
    status TEXT,
    filled REAL,
    remaining REAL,
    avg_fill_price REAL,
    last_fill_price REAL,
    why_held TEXT,
    warning_text TEXT,
    is_bracket_exit_leg INTEGER NOT NULL DEFAULT 0,
    first_seen_at TEXT NOT NULL,
    updated_at TEXT NOT NULL,
    raw TEXT NOT NULL DEFAULT '{}',
    PRIMARY KEY (client_id, order_id)
);

CREATE TABLE IF NOT EXISTS executions (
    exec_id TEXT PRIMARY KEY,
    order_id INTEGER,
    perm_id INTEGER,
    client_id INTEGER,
    client_order_id TEXT,
    account TEXT,
    con_id INTEGER,
    symbol TEXT,
    sec_type TEXT,
    exchange TEXT,
    currency TEXT,
    side TEXT,
    shares REAL,
    price REAL,
    cum_qty REAL,
    avg_price REAL,
    exchange_exec TEXT,
    exec_time TEXT,
    commission REAL,
    commission_currency TEXT,
    realized_pnl REAL,
    recorded_at TEXT NOT NULL,
    updated_at TEXT NOT NULL,
    raw TEXT NOT NULL DEFAULT '{}'
);

CREATE TABLE IF NOT EXISTS broker_events (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    ts TEXT NOT NULL,
    seq INTEGER,
    topic TEXT NOT NULL,
    symbol TEXT,
    event_type TEXT,
    payload TEXT NOT NULL DEFAULT '{}'
);
"""


class IpcError(RuntimeError):
    """Raised when an IPC call to the broker socket fails."""


@dataclass(frozen=True)
class RecorderConfig:
    socket_path: str = "/run/ibkrd/ibkrd.sock"
    database_url: str = ""
    postgres_host: str = "postgres"
    postgres_port: int = 5432
    postgres_db: str = "t1x"
    postgres_user: str = "t1x"
    postgres_password: str = ""
    schema_sql_path: str = DEFAULT_SCHEMA_PATH
    host: str = "0.0.0.0"
    port: int = 9109
    ipc_timeout_seconds: float = 3.0
    snapshot_interval_seconds: float = 30.0
    empty_refresh_cooldown_seconds: float = 30.0
    snapshot_retention_days: int = 0
    topics: tuple[str, ...] = DEFAULT_TOPICS
    log_level: str = "INFO"

    @classmethod
    def from_env(cls) -> RecorderConfig:
        raw_topics = os.getenv("RECORDER_TOPICS", ",".join(DEFAULT_TOPICS))
        topics = tuple(t.strip().lower() for t in raw_topics.split(",") if t.strip())
        if not topics:
            topics = DEFAULT_TOPICS
        return cls(
            socket_path=os.getenv("IBKRD_SOCKET", "/run/ibkrd/ibkrd.sock"),
            database_url=os.getenv("DATABASE_URL", "").strip(),
            postgres_host=os.getenv("POSTGRES_HOST", "postgres"),
            postgres_port=int(os.getenv("POSTGRES_PORT", "5432")),
            postgres_db=os.getenv("POSTGRES_DB", "t1x"),
            postgres_user=os.getenv("POSTGRES_USER", "t1x"),
            postgres_password=os.getenv("POSTGRES_PASSWORD", ""),
            schema_sql_path=os.getenv("SCHEMA_SQL_PATH", DEFAULT_SCHEMA_PATH),
            host=os.getenv("RECORDER_HOST", "0.0.0.0"),
            port=int(os.getenv("RECORDER_PORT", "9109")),
            ipc_timeout_seconds=float(os.getenv("IPC_TIMEOUT_SECONDS", "3.0")),
            snapshot_interval_seconds=float(os.getenv("SNAPSHOT_INTERVAL_SECONDS", "30.0")),
            empty_refresh_cooldown_seconds=float(
                os.getenv("EMPTY_REFRESH_COOLDOWN_SECONDS", "30.0")
            ),
            snapshot_retention_days=int(os.getenv("SNAPSHOT_RETENTION_DAYS", "0")),
            topics=topics,
            log_level=os.getenv("LOG_LEVEL", "INFO").upper(),
        )


def _utc_now() -> datetime:
    return datetime.now(timezone.utc)


def _ms_to_dt(ms: Any) -> datetime | None:
    if isinstance(ms, (int, float)) and not isinstance(ms, bool) and math.isfinite(ms) and ms > 0:
        return datetime.fromtimestamp(float(ms) / 1000.0, tz=timezone.utc)
    return None


def _opt_float(value: Any) -> float | None:
    if isinstance(value, (int, float)) and not isinstance(value, bool) and math.isfinite(value):
        return float(value)
    return None


def _opt_int(value: Any) -> int | None:
    if isinstance(value, int) and not isinstance(value, bool):
        return value
    return None


def _opt_bool(value: Any) -> bool | None:
    if isinstance(value, bool):
        return value
    return None


def _opt_str(value: Any) -> str | None:
    if value is None:
        return None
    text = str(value)
    return text if text != "" else None


def _extract_order_row(order: dict[str, Any], now_dt: datetime) -> dict[str, Any]:
    contract = order.get("contract") if isinstance(order.get("contract"), dict) else {}
    return {
        "client_id": _opt_int(order.get("client_id")) or 0,
        "order_id": _opt_int(order.get("order_id")) or 0,
        "perm_id": _opt_int(order.get("perm_id")),
        "parent_id": _opt_int(order.get("parent_id")),
        "client_order_id": _opt_str(order.get("client_order_id")),
        "account": _opt_str(order.get("account")),
        "con_id": _opt_int(contract.get("con_id")),
        "symbol": _opt_str(contract.get("symbol")),
        "sec_type": _opt_str(contract.get("sec_type")),
        "exchange": _opt_str(contract.get("exchange")),
        "currency": _opt_str(contract.get("currency")),
        "action": _opt_str(order.get("action")),
        "order_type": _opt_str(order.get("order_type")),
        "total_quantity": _opt_float(order.get("total_quantity")),
        "limit_price": _opt_float(order.get("limit_price")),
        "stop_price": _opt_float(order.get("stop_price")),
        "tif": _opt_str(order.get("tif")),
        "status": _opt_str(order.get("status")),
        "filled": _opt_float(order.get("filled")),
        "remaining": _opt_float(order.get("remaining")),
        "avg_fill_price": _opt_float(order.get("avg_fill_price")),
        "last_fill_price": _opt_float(order.get("last_fill_price")),
        "why_held": _opt_str(order.get("why_held")),
        "warning_text": _opt_str(order.get("warning_text")),
        "is_bracket_exit_leg": bool(order.get("is_bracket_exit_leg", False)),
        "first_seen_at": now_dt,
        "updated_at": _ms_to_dt(order.get("updated_at_ms")) or now_dt,
        "raw": json.dumps(order, separators=(",", ":")),
    }


def _extract_execution_row(exe: dict[str, Any], now_dt: datetime) -> dict[str, Any] | None:
    exec_id = _opt_str(exe.get("exec_id"))
    if not exec_id:
        return None
    contract = exe.get("contract") if isinstance(exe.get("contract"), dict) else {}
    return {
        "exec_id": exec_id,
        "order_id": _opt_int(exe.get("order_id")),
        "perm_id": _opt_int(exe.get("perm_id")),
        "client_id": _opt_int(exe.get("client_id")),
        "client_order_id": _opt_str(exe.get("client_order_id")),
        "account": _opt_str(exe.get("account")),
        "con_id": _opt_int(contract.get("con_id")),
        "symbol": _opt_str(contract.get("symbol")),
        "sec_type": _opt_str(contract.get("sec_type")),
        "exchange": _opt_str(contract.get("exchange")),
        "currency": _opt_str(contract.get("currency")),
        "side": _opt_str(exe.get("side")),
        "shares": _opt_float(exe.get("shares")),
        "price": _opt_float(exe.get("price")),
        "cum_qty": _opt_float(exe.get("cum_qty")),
        "avg_price": _opt_float(exe.get("avg_price")),
        "exchange_exec": _opt_str(exe.get("exchange")),
        "exec_time": _opt_str(exe.get("time")),
        "commission": _opt_float(exe.get("commission")),
        "commission_currency": _opt_str(exe.get("commission_currency")),
        "realized_pnl": _opt_float(exe.get("realized_pnl")),
        "recorded_at": now_dt,
        "updated_at": now_dt,
        "raw": json.dumps(exe, separators=(",", ":")),
    }


def _extract_event_row(event: dict[str, Any], now_dt: datetime) -> dict[str, Any]:
    topic = str(event.get("event") or "unknown")
    data = event.get("data") if isinstance(event.get("data"), dict) else {}
    symbol = _opt_str(data.get("symbol"))
    if not symbol and isinstance(data.get("contract"), dict):
        symbol = _opt_str(data["contract"].get("symbol"))
    if not symbol and isinstance(data.get("pnl"), dict):
        symbol = _opt_str(data["pnl"].get("symbol"))
    event_type = _opt_str(data.get("type"))
    if not event_type and topic == "order_status":
        event_type = _opt_str(data.get("status"))
    return {
        "ts": _ms_to_dt(event.get("ts")) or now_dt,
        "seq": _opt_int(event.get("seq")),
        "topic": topic,
        "symbol": symbol,
        "event_type": event_type,
        "payload": json.dumps(data, separators=(",", ":")),
    }


def _extract_broker_snapshot_row(health: dict[str, Any], ts_dt: datetime) -> dict[str, Any]:
    risk = health.get("risk") if isinstance(health.get("risk"), dict) else {}
    pacing = health.get("pacing") if isinstance(health.get("pacing"), dict) else {}
    return {
        "ts": ts_dt,
        "connected": health.get("connected") is True,
        "server_version": _opt_int(health.get("server_version")),
        "next_order_id": _opt_int(health.get("next_order_id")),
        "default_account": _opt_str(health.get("default_account")),
        "position_count": _opt_int(health.get("position_count")) or 0,
        "account_count": _opt_int(health.get("account_count")) or 0,
        "open_order_count": _opt_int(health.get("open_order_count")) or 0,
        "execution_count": _opt_int(health.get("execution_count")) or 0,
        "subscriber_count": _opt_int(health.get("subscriber_count")) or 0,
        "trading_enabled": _opt_bool(risk.get("trading_enabled")),
        "allow_trading": _opt_bool(risk.get("allow_trading")),
        "read_only_api": _opt_bool(risk.get("read_only_api")),
        "kill_switch_tripped": _opt_bool(risk.get("kill_switch_tripped")),
        "kill_switch_reason": _opt_str(risk.get("kill_switch_reason")),
        "last_daily_pnl": _opt_float(risk.get("last_daily_pnl")),
        "last_net_liquidation": _opt_float(risk.get("last_net_liquidation")),
        "messages_last_1s": _opt_int(pacing.get("messages_last_1s")),
        "historical_last_10m": _opt_int(pacing.get("historical_last_10m")),
        "active_mkt_data_lines": _opt_int(pacing.get("active_mkt_data_lines")),
        "active_tick_by_tick_lines": _opt_int(pacing.get("active_tick_by_tick_lines")),
        "active_bar_streams": _opt_int(pacing.get("active_bar_streams")),
        "pacing_violations": _opt_int(pacing.get("violations")),
        "cooldown_remaining_ms": _opt_int(pacing.get("cooldown_remaining_ms")),
        "last_error": _opt_str(health.get("last_error")),
    }


def _extract_account_snapshot_rows(
    accounts: dict[str, Any],
    pnl: dict[str, Any] | None,
    ts_dt: datetime,
) -> list[dict[str, Any]]:
    acct_pnl_map: dict[str, dict[str, Any]] = {}
    if isinstance(pnl, dict) and isinstance(pnl.get("account_pnl"), dict):
        ap = pnl["account_pnl"]
        acct_key = _opt_str(ap.get("account")) or _opt_str(pnl.get("account"))
        if acct_key:
            acct_pnl_map[acct_key] = ap

    rows: list[dict[str, Any]] = []
    for key, summary in sorted(accounts.items()):
        if not isinstance(summary, dict):
            continue
        account = str(summary.get("account") or key)
        ap = acct_pnl_map.get(account, {})
        cash = summary.get("cash_by_currency")
        if not isinstance(cash, dict):
            cash = {}
        rows.append(
            {
                "ts": ts_dt,
                "account": account,
                "base_currency": _opt_str(summary.get("base_currency")),
                "net_liquidation": _opt_float(summary.get("net_liquidation")),
                "buying_power": _opt_float(summary.get("buying_power")),
                "available_funds": _opt_float(summary.get("available_funds")),
                "init_margin_req": _opt_float(summary.get("init_margin_req")),
                "maint_margin_req": _opt_float(summary.get("maint_margin_req")),
                "excess_liquidity": _opt_float(summary.get("excess_liquidity")),
                "gross_position_value": _opt_float(summary.get("gross_position_value")),
                "total_cash_value": _opt_float(summary.get("total_cash_value")),
                "cash_by_currency": json.dumps(cash, separators=(",", ":")),
                "daily_pnl": _opt_float(ap.get("daily_pnl")),
                "unrealized_pnl": _opt_float(ap.get("unrealized_pnl")),
                "realized_pnl": _opt_float(ap.get("realized_pnl")),
                "source_updated_at": _ms_to_dt(summary.get("updated_at_ms")),
            }
        )
    return rows


def _extract_position_snapshot_rows(
    positions: list[Any], ts_dt: datetime
) -> list[dict[str, Any]]:
    rows: list[dict[str, Any]] = []
    for pos in positions:
        if not isinstance(pos, dict):
            continue
        con_id = _opt_int(pos.get("con_id"))
        symbol = _opt_str(pos.get("symbol"))
        qty = _opt_float(pos.get("position"))
        if con_id is None or not symbol or qty is None:
            continue
        rows.append(
            {
                "ts": ts_dt,
                "account": str(pos.get("account") or "unknown"),
                "con_id": con_id,
                "symbol": symbol,
                "sec_type": _opt_str(pos.get("sec_type")),
                "exchange": _opt_str(pos.get("exchange")),
                "currency": _opt_str(pos.get("currency")),
                "position": qty,
                "avg_cost": _opt_float(pos.get("avg_cost")),
                "market_value": _opt_float(pos.get("market_value")),
                "daily_pnl": _opt_float(pos.get("daily_pnl")),
                "unrealized_pnl": _opt_float(pos.get("unrealized_pnl")),
                "realized_pnl": _opt_float(pos.get("realized_pnl")),
            }
        )
    return rows


class PostgresStorage:
    """Thread-safe PostgreSQL storage backend using psycopg 3."""

    def __init__(self, config: RecorderConfig) -> None:
        import psycopg  # noqa: PLC0415

        self._psycopg = psycopg
        self._config = config
        self._lock = threading.Lock()
        self._conn: Any = None

    def _connect(self) -> Any:
        if self._config.database_url:
            conn = self._psycopg.connect(self._config.database_url, autocommit=False)
        else:
            conn = self._psycopg.connect(
                host=self._config.postgres_host,
                port=self._config.postgres_port,
                dbname=self._config.postgres_db,
                user=self._config.postgres_user,
                password=self._config.postgres_password,
                autocommit=False,
            )
        return conn

    def _ensure_conn(self) -> Any:
        if self._conn is not None and not self._conn.closed:
            return self._conn
        conn = self._connect()
        schema_sql = Path(self._config.schema_sql_path).read_text(encoding="utf-8")
        with conn.cursor() as cur:
            cur.execute(schema_sql)
        conn.commit()
        self._conn = conn
        LOGGER.info("connected to PostgreSQL and ensured schema")
        return conn

    def _run_tx(self, fn: Any) -> Any:
        with self._lock:
            conn = self._ensure_conn()
            try:
                with conn.cursor() as cur:
                    result = fn(cur)
                conn.commit()
                return result
            except Exception:
                try:
                    conn.rollback()
                except Exception:
                    pass
                if conn.closed or conn.broken:
                    self._conn = None
                raise

    def ping(self) -> bool:
        try:
            self._run_tx(lambda cur: cur.execute("SELECT 1"))
            return True
        except Exception as exc:
            LOGGER.warning("PostgreSQL ping failed: %s", exc)
            return False

    def write_snapshot(
        self,
        broker_row: dict[str, Any],
        account_rows: list[dict[str, Any]],
        position_rows: list[dict[str, Any]],
        order_rows: list[dict[str, Any]],
        exec_rows: list[dict[str, Any]],
    ) -> None:
        def _tx(cur: Any) -> None:
            self._insert_broker_snapshot(cur, broker_row)
            for row in account_rows:
                self._upsert_account_snapshot(cur, row)
            for row in position_rows:
                self._upsert_position_snapshot(cur, row)
            for row in order_rows:
                self._upsert_order(cur, row)
            for row in exec_rows:
                self._upsert_execution(cur, row)

        self._run_tx(_tx)

    def write_event(
        self,
        event_row: dict[str, Any],
        topic: str,
        raw_data: dict[str, Any],
        now_dt: datetime,
    ) -> None:
        def _tx(cur: Any) -> None:
            cur.execute(
                """
                INSERT INTO broker_events (ts, seq, topic, symbol, event_type, payload)
                VALUES (%(ts)s, %(seq)s, %(topic)s, %(symbol)s, %(event_type)s, %(payload)s::jsonb)
                """,
                event_row,
            )
            if topic == "order_status" and "order_id" in raw_data:
                self._upsert_order(cur, _extract_order_row(raw_data, now_dt))
            elif topic == "execution":
                exec_row = _extract_execution_row(raw_data, now_dt)
                if exec_row is not None:
                    self._upsert_execution(cur, exec_row)
            elif topic == "commission":
                exec_id = _opt_str(raw_data.get("exec_id"))
                if exec_id:
                    cur.execute(
                        """
                        UPDATE executions
                        SET commission = COALESCE(%s, commission),
                            commission_currency = COALESCE(%s, commission_currency),
                            realized_pnl = COALESCE(%s, realized_pnl),
                            updated_at = %s
                        WHERE exec_id = %s
                        """,
                        (
                            _opt_float(raw_data.get("commission_and_fees")),
                            _opt_str(raw_data.get("currency")),
                            _opt_float(raw_data.get("realized_pnl")),
                            now_dt,
                            exec_id,
                        ),
                    )

        self._run_tx(_tx)

    def prune_snapshots(self, cutoff: datetime) -> int:
        def _tx(cur: Any) -> int:
            deleted = 0
            for table in ("broker_snapshots", "account_snapshots", "position_snapshots"):
                cur.execute(f"DELETE FROM {table} WHERE ts < %s", (cutoff,))
                deleted += cur.rowcount or 0
            return deleted

        return int(self._run_tx(_tx))

    def close(self) -> None:
        with self._lock:
            if self._conn is not None:
                try:
                    self._conn.close()
                except Exception:
                    pass
                self._conn = None

    @staticmethod
    def _insert_broker_snapshot(cur: Any, row: dict[str, Any]) -> None:
        cur.execute(
            """
            INSERT INTO broker_snapshots (
                ts, connected, server_version, next_order_id, default_account,
                position_count, account_count, open_order_count, execution_count,
                subscriber_count, trading_enabled, allow_trading, read_only_api,
                kill_switch_tripped, kill_switch_reason, last_daily_pnl,
                last_net_liquidation, messages_last_1s, historical_last_10m,
                active_mkt_data_lines, active_tick_by_tick_lines, active_bar_streams,
                pacing_violations, cooldown_remaining_ms, last_error
            ) VALUES (
                %(ts)s, %(connected)s, %(server_version)s, %(next_order_id)s, %(default_account)s,
                %(position_count)s, %(account_count)s, %(open_order_count)s, %(execution_count)s,
                %(subscriber_count)s, %(trading_enabled)s, %(allow_trading)s, %(read_only_api)s,
                %(kill_switch_tripped)s, %(kill_switch_reason)s, %(last_daily_pnl)s,
                %(last_net_liquidation)s, %(messages_last_1s)s, %(historical_last_10m)s,
                %(active_mkt_data_lines)s, %(active_tick_by_tick_lines)s, %(active_bar_streams)s,
                %(pacing_violations)s, %(cooldown_remaining_ms)s, %(last_error)s
            )
            """,
            row,
        )

    @staticmethod
    def _upsert_account_snapshot(cur: Any, row: dict[str, Any]) -> None:
        cur.execute(
            """
            INSERT INTO account_snapshots (
                ts, account, base_currency, net_liquidation, buying_power,
                available_funds, init_margin_req, maint_margin_req, excess_liquidity,
                gross_position_value, total_cash_value, cash_by_currency,
                daily_pnl, unrealized_pnl, realized_pnl, source_updated_at
            ) VALUES (
                %(ts)s, %(account)s, %(base_currency)s, %(net_liquidation)s, %(buying_power)s,
                %(available_funds)s, %(init_margin_req)s, %(maint_margin_req)s, %(excess_liquidity)s,
                %(gross_position_value)s, %(total_cash_value)s, %(cash_by_currency)s::jsonb,
                %(daily_pnl)s, %(unrealized_pnl)s, %(realized_pnl)s, %(source_updated_at)s
            )
            ON CONFLICT (ts, account) DO UPDATE SET
                base_currency = EXCLUDED.base_currency,
                net_liquidation = EXCLUDED.net_liquidation,
                buying_power = EXCLUDED.buying_power,
                available_funds = EXCLUDED.available_funds,
                init_margin_req = EXCLUDED.init_margin_req,
                maint_margin_req = EXCLUDED.maint_margin_req,
                excess_liquidity = EXCLUDED.excess_liquidity,
                gross_position_value = EXCLUDED.gross_position_value,
                total_cash_value = EXCLUDED.total_cash_value,
                cash_by_currency = EXCLUDED.cash_by_currency,
                daily_pnl = COALESCE(EXCLUDED.daily_pnl, account_snapshots.daily_pnl),
                unrealized_pnl = COALESCE(EXCLUDED.unrealized_pnl, account_snapshots.unrealized_pnl),
                realized_pnl = COALESCE(EXCLUDED.realized_pnl, account_snapshots.realized_pnl),
                source_updated_at = EXCLUDED.source_updated_at
            """,
            row,
        )

    @staticmethod
    def _upsert_position_snapshot(cur: Any, row: dict[str, Any]) -> None:
        cur.execute(
            """
            INSERT INTO position_snapshots (
                ts, account, con_id, symbol, sec_type, exchange, currency,
                position, avg_cost, market_value, daily_pnl, unrealized_pnl, realized_pnl
            ) VALUES (
                %(ts)s, %(account)s, %(con_id)s, %(symbol)s, %(sec_type)s, %(exchange)s, %(currency)s,
                %(position)s, %(avg_cost)s, %(market_value)s, %(daily_pnl)s, %(unrealized_pnl)s, %(realized_pnl)s
            )
            ON CONFLICT (ts, account, con_id) DO UPDATE SET
                position = EXCLUDED.position,
                avg_cost = EXCLUDED.avg_cost,
                market_value = EXCLUDED.market_value,
                daily_pnl = EXCLUDED.daily_pnl,
                unrealized_pnl = EXCLUDED.unrealized_pnl,
                realized_pnl = EXCLUDED.realized_pnl
            """,
            row,
        )

    @staticmethod
    def _upsert_order(cur: Any, row: dict[str, Any]) -> None:
        cur.execute(
            """
            INSERT INTO orders (
                client_id, order_id, perm_id, parent_id, client_order_id, account,
                con_id, symbol, sec_type, exchange, currency, action, order_type,
                total_quantity, limit_price, stop_price, tif, status, filled, remaining,
                avg_fill_price, last_fill_price, why_held, warning_text,
                is_bracket_exit_leg, first_seen_at, updated_at, raw
            ) VALUES (
                %(client_id)s, %(order_id)s, %(perm_id)s, %(parent_id)s, %(client_order_id)s, %(account)s,
                %(con_id)s, %(symbol)s, %(sec_type)s, %(exchange)s, %(currency)s, %(action)s, %(order_type)s,
                %(total_quantity)s, %(limit_price)s, %(stop_price)s, %(tif)s, %(status)s, %(filled)s, %(remaining)s,
                %(avg_fill_price)s, %(last_fill_price)s, %(why_held)s, %(warning_text)s,
                %(is_bracket_exit_leg)s, %(first_seen_at)s, %(updated_at)s, %(raw)s::jsonb
            )
            ON CONFLICT (client_id, order_id) DO UPDATE SET
                perm_id = COALESCE(NULLIF(EXCLUDED.perm_id, 0), orders.perm_id),
                parent_id = EXCLUDED.parent_id,
                client_order_id = COALESCE(EXCLUDED.client_order_id, orders.client_order_id),
                account = COALESCE(EXCLUDED.account, orders.account),
                con_id = COALESCE(NULLIF(EXCLUDED.con_id, 0), orders.con_id),
                symbol = COALESCE(EXCLUDED.symbol, orders.symbol),
                sec_type = COALESCE(EXCLUDED.sec_type, orders.sec_type),
                exchange = COALESCE(EXCLUDED.exchange, orders.exchange),
                currency = COALESCE(EXCLUDED.currency, orders.currency),
                action = COALESCE(EXCLUDED.action, orders.action),
                order_type = COALESCE(EXCLUDED.order_type, orders.order_type),
                total_quantity = EXCLUDED.total_quantity,
                limit_price = COALESCE(EXCLUDED.limit_price, orders.limit_price),
                stop_price = COALESCE(EXCLUDED.stop_price, orders.stop_price),
                tif = COALESCE(EXCLUDED.tif, orders.tif),
                status = EXCLUDED.status,
                filled = EXCLUDED.filled,
                remaining = EXCLUDED.remaining,
                avg_fill_price = EXCLUDED.avg_fill_price,
                last_fill_price = EXCLUDED.last_fill_price,
                why_held = EXCLUDED.why_held,
                warning_text = EXCLUDED.warning_text,
                is_bracket_exit_leg = EXCLUDED.is_bracket_exit_leg,
                updated_at = EXCLUDED.updated_at,
                raw = EXCLUDED.raw
            WHERE EXCLUDED.updated_at >= orders.updated_at
            """,
            row,
        )

    @staticmethod
    def _upsert_execution(cur: Any, row: dict[str, Any]) -> None:
        cur.execute(
            """
            INSERT INTO executions (
                exec_id, order_id, perm_id, client_id, client_order_id, account,
                con_id, symbol, sec_type, exchange, currency, side, shares, price,
                cum_qty, avg_price, exchange_exec, exec_time, commission,
                commission_currency, realized_pnl, recorded_at, updated_at, raw
            ) VALUES (
                %(exec_id)s, %(order_id)s, %(perm_id)s, %(client_id)s, %(client_order_id)s, %(account)s,
                %(con_id)s, %(symbol)s, %(sec_type)s, %(exchange)s, %(currency)s, %(side)s, %(shares)s, %(price)s,
                %(cum_qty)s, %(avg_price)s, %(exchange_exec)s, %(exec_time)s, %(commission)s,
                %(commission_currency)s, %(realized_pnl)s, %(recorded_at)s, %(updated_at)s, %(raw)s::jsonb
            )
            ON CONFLICT (exec_id) DO UPDATE SET
                commission = COALESCE(EXCLUDED.commission, executions.commission),
                commission_currency = COALESCE(EXCLUDED.commission_currency, executions.commission_currency),
                realized_pnl = COALESCE(EXCLUDED.realized_pnl, executions.realized_pnl),
                updated_at = EXCLUDED.updated_at,
                raw = EXCLUDED.raw
            """,
            row,
        )


def _sqlite_row(row: dict[str, Any]) -> dict[str, Any]:
    out: dict[str, Any] = {}
    for k, v in row.items():
        if isinstance(v, datetime):
            out[k] = v.isoformat()
        elif isinstance(v, bool):
            out[k] = 1 if v else 0
        else:
            out[k] = v
    return out


class SqliteStorage:
    """Zero-dependency SQLite storage backend for local dev and unit tests."""

    def __init__(self, database_url: str) -> None:
        if database_url == "sqlite:///:memory:":
            self._path = ":memory:"
        else:
            self._path = database_url[len("sqlite:///"):]
            parent = Path(self._path).parent
            if str(parent) not in {"", "."}:
                parent.mkdir(parents=True, exist_ok=True)
        self._lock = threading.Lock()
        self._conn = sqlite3.connect(self._path, check_same_thread=False)
        self._conn.executescript(SQLITE_SCHEMA_SQL)
        self._conn.commit()

    def ping(self) -> bool:
        with self._lock:
            self._conn.execute("SELECT 1").fetchone()
        return True

    def write_snapshot(
        self,
        broker_row: dict[str, Any],
        account_rows: list[dict[str, Any]],
        position_rows: list[dict[str, Any]],
        order_rows: list[dict[str, Any]],
        exec_rows: list[dict[str, Any]],
    ) -> None:
        with self._lock:
            cur = self._conn.cursor()
            self._insert_broker_snapshot(cur, broker_row)
            for row in account_rows:
                self._upsert_account_snapshot(cur, row)
            for row in position_rows:
                self._upsert_position_snapshot(cur, row)
            for row in order_rows:
                self._upsert_order(cur, row)
            for row in exec_rows:
                self._upsert_execution(cur, row)
            self._conn.commit()

    def write_event(
        self,
        event_row: dict[str, Any],
        topic: str,
        raw_data: dict[str, Any],
        now_dt: datetime,
    ) -> None:
        with self._lock:
            cur = self._conn.cursor()
            cur.execute(
                """
                INSERT INTO broker_events (ts, seq, topic, symbol, event_type, payload)
                VALUES (:ts, :seq, :topic, :symbol, :event_type, :payload)
                """,
                _sqlite_row(event_row),
            )
            if topic == "order_status" and "order_id" in raw_data:
                self._upsert_order(cur, _extract_order_row(raw_data, now_dt))
            elif topic == "execution":
                exec_row = _extract_execution_row(raw_data, now_dt)
                if exec_row is not None:
                    self._upsert_execution(cur, exec_row)
            elif topic == "commission":
                exec_id = _opt_str(raw_data.get("exec_id"))
                if exec_id:
                    cur.execute(
                        """
                        UPDATE executions
                        SET commission = COALESCE(?, commission),
                            commission_currency = COALESCE(?, commission_currency),
                            realized_pnl = COALESCE(?, realized_pnl),
                            updated_at = ?
                        WHERE exec_id = ?
                        """,
                        (
                            _opt_float(raw_data.get("commission_and_fees")),
                            _opt_str(raw_data.get("currency")),
                            _opt_float(raw_data.get("realized_pnl")),
                            now_dt.isoformat(),
                            exec_id,
                        ),
                    )
            self._conn.commit()

    def prune_snapshots(self, cutoff: datetime) -> int:
        cutoff_iso = cutoff.isoformat()
        with self._lock:
            cur = self._conn.cursor()
            deleted = 0
            for table in ("broker_snapshots", "account_snapshots", "position_snapshots"):
                cur.execute(f"DELETE FROM {table} WHERE ts < ?", (cutoff_iso,))
                deleted += cur.rowcount if cur.rowcount and cur.rowcount > 0 else 0
            self._conn.commit()
            return deleted

    def close(self) -> None:
        with self._lock:
            self._conn.close()

    @staticmethod
    def _insert_broker_snapshot(cur: sqlite3.Cursor, row: dict[str, Any]) -> None:
        cur.execute(
            """
            INSERT INTO broker_snapshots (
                ts, connected, server_version, next_order_id, default_account,
                position_count, account_count, open_order_count, execution_count,
                subscriber_count, trading_enabled, allow_trading, read_only_api,
                kill_switch_tripped, kill_switch_reason, last_daily_pnl,
                last_net_liquidation, messages_last_1s, historical_last_10m,
                active_mkt_data_lines, active_tick_by_tick_lines, active_bar_streams,
                pacing_violations, cooldown_remaining_ms, last_error
            ) VALUES (
                :ts, :connected, :server_version, :next_order_id, :default_account,
                :position_count, :account_count, :open_order_count, :execution_count,
                :subscriber_count, :trading_enabled, :allow_trading, :read_only_api,
                :kill_switch_tripped, :kill_switch_reason, :last_daily_pnl,
                :last_net_liquidation, :messages_last_1s, :historical_last_10m,
                :active_mkt_data_lines, :active_tick_by_tick_lines, :active_bar_streams,
                :pacing_violations, :cooldown_remaining_ms, :last_error
            )
            """,
            _sqlite_row(row),
        )

    @staticmethod
    def _upsert_account_snapshot(cur: sqlite3.Cursor, row: dict[str, Any]) -> None:
        cur.execute(
            """
            INSERT INTO account_snapshots (
                ts, account, base_currency, net_liquidation, buying_power,
                available_funds, init_margin_req, maint_margin_req, excess_liquidity,
                gross_position_value, total_cash_value, cash_by_currency,
                daily_pnl, unrealized_pnl, realized_pnl, source_updated_at
            ) VALUES (
                :ts, :account, :base_currency, :net_liquidation, :buying_power,
                :available_funds, :init_margin_req, :maint_margin_req, :excess_liquidity,
                :gross_position_value, :total_cash_value, :cash_by_currency,
                :daily_pnl, :unrealized_pnl, :realized_pnl, :source_updated_at
            )
            ON CONFLICT (ts, account) DO UPDATE SET
                base_currency = excluded.base_currency,
                net_liquidation = excluded.net_liquidation,
                buying_power = excluded.buying_power,
                available_funds = excluded.available_funds,
                init_margin_req = excluded.init_margin_req,
                maint_margin_req = excluded.maint_margin_req,
                excess_liquidity = excluded.excess_liquidity,
                gross_position_value = excluded.gross_position_value,
                total_cash_value = excluded.total_cash_value,
                cash_by_currency = excluded.cash_by_currency,
                daily_pnl = COALESCE(excluded.daily_pnl, account_snapshots.daily_pnl),
                unrealized_pnl = COALESCE(excluded.unrealized_pnl, account_snapshots.unrealized_pnl),
                realized_pnl = COALESCE(excluded.realized_pnl, account_snapshots.realized_pnl),
                source_updated_at = excluded.source_updated_at
            """,
            _sqlite_row(row),
        )

    @staticmethod
    def _upsert_position_snapshot(cur: sqlite3.Cursor, row: dict[str, Any]) -> None:
        cur.execute(
            """
            INSERT INTO position_snapshots (
                ts, account, con_id, symbol, sec_type, exchange, currency,
                position, avg_cost, market_value, daily_pnl, unrealized_pnl, realized_pnl
            ) VALUES (
                :ts, :account, :con_id, :symbol, :sec_type, :exchange, :currency,
                :position, :avg_cost, :market_value, :daily_pnl, :unrealized_pnl, :realized_pnl
            )
            ON CONFLICT (ts, account, con_id) DO UPDATE SET
                position = excluded.position,
                avg_cost = excluded.avg_cost,
                market_value = excluded.market_value,
                daily_pnl = excluded.daily_pnl,
                unrealized_pnl = excluded.unrealized_pnl,
                realized_pnl = excluded.realized_pnl
            """,
            _sqlite_row(row),
        )

    @staticmethod
    def _upsert_order(cur: sqlite3.Cursor, row: dict[str, Any]) -> None:
        cur.execute(
            """
            INSERT INTO orders (
                client_id, order_id, perm_id, parent_id, client_order_id, account,
                con_id, symbol, sec_type, exchange, currency, action, order_type,
                total_quantity, limit_price, stop_price, tif, status, filled, remaining,
                avg_fill_price, last_fill_price, why_held, warning_text,
                is_bracket_exit_leg, first_seen_at, updated_at, raw
            ) VALUES (
                :client_id, :order_id, :perm_id, :parent_id, :client_order_id, :account,
                :con_id, :symbol, :sec_type, :exchange, :currency, :action, :order_type,
                :total_quantity, :limit_price, :stop_price, :tif, :status, :filled, :remaining,
                :avg_fill_price, :last_fill_price, :why_held, :warning_text,
                :is_bracket_exit_leg, :first_seen_at, :updated_at, :raw
            )
            ON CONFLICT (client_id, order_id) DO UPDATE SET
                perm_id = COALESCE(NULLIF(excluded.perm_id, 0), orders.perm_id),
                parent_id = excluded.parent_id,
                client_order_id = COALESCE(excluded.client_order_id, orders.client_order_id),
                account = COALESCE(excluded.account, orders.account),
                con_id = COALESCE(NULLIF(excluded.con_id, 0), orders.con_id),
                symbol = COALESCE(excluded.symbol, orders.symbol),
                sec_type = COALESCE(excluded.sec_type, orders.sec_type),
                exchange = COALESCE(excluded.exchange, orders.exchange),
                currency = COALESCE(excluded.currency, orders.currency),
                action = COALESCE(excluded.action, orders.action),
                order_type = COALESCE(excluded.order_type, orders.order_type),
                total_quantity = excluded.total_quantity,
                limit_price = COALESCE(excluded.limit_price, orders.limit_price),
                stop_price = COALESCE(excluded.stop_price, orders.stop_price),
                tif = COALESCE(excluded.tif, orders.tif),
                status = excluded.status,
                filled = excluded.filled,
                remaining = excluded.remaining,
                avg_fill_price = excluded.avg_fill_price,
                last_fill_price = excluded.last_fill_price,
                why_held = excluded.why_held,
                warning_text = excluded.warning_text,
                is_bracket_exit_leg = excluded.is_bracket_exit_leg,
                updated_at = excluded.updated_at,
                raw = excluded.raw
            WHERE excluded.updated_at >= orders.updated_at
            """,
            _sqlite_row(row),
        )

    @staticmethod
    def _upsert_execution(cur: sqlite3.Cursor, row: dict[str, Any]) -> None:
        cur.execute(
            """
            INSERT INTO executions (
                exec_id, order_id, perm_id, client_id, client_order_id, account,
                con_id, symbol, sec_type, exchange, currency, side, shares, price,
                cum_qty, avg_price, exchange_exec, exec_time, commission,
                commission_currency, realized_pnl, recorded_at, updated_at, raw
            ) VALUES (
                :exec_id, :order_id, :perm_id, :client_id, :client_order_id, :account,
                :con_id, :symbol, :sec_type, :exchange, :currency, :side, :shares, :price,
                :cum_qty, :avg_price, :exchange_exec, :exec_time, :commission,
                :commission_currency, :realized_pnl, :recorded_at, :updated_at, :raw
            )
            ON CONFLICT (exec_id) DO UPDATE SET
                commission = COALESCE(excluded.commission, executions.commission),
                commission_currency = COALESCE(excluded.commission_currency, executions.commission_currency),
                realized_pnl = COALESCE(excluded.realized_pnl, executions.realized_pnl),
                updated_at = excluded.updated_at,
                raw = excluded.raw
            """,
            _sqlite_row(row),
        )


def build_storage(config: RecorderConfig) -> PostgresStorage | SqliteStorage:
    if config.database_url.startswith("sqlite:///"):
        return SqliteStorage(config.database_url)
    return PostgresStorage(config)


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


class RecorderMetrics:
    """Thread-safe self-observability counters exposed on /metrics."""

    def __init__(self) -> None:
        self._lock = threading.Lock()
        self.db_connected = False
        self.event_stream_connected = False
        self.snapshots_written = 0
        self.events_written = 0
        self.write_errors = 0
        self.ipc_errors = 0
        self.pruned_rows = 0

    def render(self) -> str:
        with self._lock:
            lines = [
                "# HELP t1x_recorder_up Whether the broker database recorder process is up.",
                "# TYPE t1x_recorder_up gauge",
                "t1x_recorder_up 1",
                "# HELP t1x_recorder_db_connected Whether the last database operation succeeded (1=yes, 0=no).",
                "# TYPE t1x_recorder_db_connected gauge",
                f"t1x_recorder_db_connected {1 if self.db_connected else 0}",
                "# HELP t1x_recorder_event_stream_connected Whether the recorder subscribe stream is connected (1=yes, 0=no).",
                "# TYPE t1x_recorder_event_stream_connected gauge",
                f"t1x_recorder_event_stream_connected {1 if self.event_stream_connected else 0}",
                "# HELP t1x_recorder_snapshots_written_total Total periodic broker snapshots committed to the database.",
                "# TYPE t1x_recorder_snapshots_written_total counter",
                f"t1x_recorder_snapshots_written_total {self.snapshots_written}",
                "# HELP t1x_recorder_events_written_total Total broker push events committed to the database.",
                "# TYPE t1x_recorder_events_written_total counter",
                f"t1x_recorder_events_written_total {self.events_written}",
                "# HELP t1x_recorder_write_errors_total Total database write failures.",
                "# TYPE t1x_recorder_write_errors_total counter",
                f"t1x_recorder_write_errors_total {self.write_errors}",
                "# HELP t1x_recorder_ipc_errors_total Total broker IPC snapshot read failures.",
                "# TYPE t1x_recorder_ipc_errors_total counter",
                f"t1x_recorder_ipc_errors_total {self.ipc_errors}",
                "# HELP t1x_recorder_pruned_rows_total Total old snapshot rows pruned by retention policy.",
                "# TYPE t1x_recorder_pruned_rows_total counter",
                f"t1x_recorder_pruned_rows_total {self.pruned_rows}",
                "",
            ]
        return "\n".join(lines)


class BrokerRecorder:
    """Runs snapshot polling and push event persistence loops."""

    def __init__(
        self,
        config: RecorderConfig,
        storage: PostgresStorage | SqliteStorage,
        metrics: RecorderMetrics | None = None,
    ) -> None:
        self._config = config
        self._storage = storage
        self.metrics = metrics if metrics is not None else RecorderMetrics()
        self._stop_event = threading.Event()
        self._socket_lock = threading.Lock()
        self._active_socket: socket.socket | None = None
        self._threads: list[threading.Thread] = []
        self._last_account_probe = -math.inf
        self._last_pnl_probe = -math.inf
        self._pnl_has_data = False
        self._last_prune = -math.inf

    def start(self) -> None:
        if self._threads:
            return
        self.metrics.db_connected = self._storage.ping()
        t_snap = threading.Thread(target=self._snapshot_loop, name="recorder-snapshots", daemon=True)
        t_ev = threading.Thread(target=self._event_loop, name="recorder-events", daemon=True)
        self._threads = [t_snap, t_ev]
        t_snap.start()
        t_ev.start()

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
        for thread in self._threads:
            thread.join(timeout=3.0)
        self._threads.clear()
        self._storage.close()

    def _call(self, payload: dict[str, Any]) -> Any | None:
        try:
            return ipc_request(
                self._config.socket_path,
                payload,
                self._config.ipc_timeout_seconds,
            )
        except IpcError as exc:
            with self.metrics._lock:
                self.metrics.ipc_errors += 1
            LOGGER.warning("broker IPC %s failed: %s", payload.get("cmd"), exc)
            return None

    def record_snapshot_once(self) -> bool:
        ts_dt = _utc_now()
        health = self._call({"cmd": "health"})
        if not isinstance(health, dict):
            return False

        connected = health.get("connected") is True
        account_count = _opt_int(health.get("account_count")) or 0
        positions = self._call({"cmd": "positions"})
        orders = self._call({"cmd": "open_orders", "refresh": False})
        executions = self._call({"cmd": "executions", "refresh": False})

        now_mono = time.monotonic()
        cooldown = self._config.empty_refresh_cooldown_seconds
        accounts: dict[str, Any] = {}
        if account_count > 0 or (connected and (now_mono - self._last_account_probe) >= cooldown):
            if account_count == 0:
                self._last_account_probe = now_mono
            acct_resp = self._call({"cmd": "account", "refresh": False})
            if isinstance(acct_resp, dict):
                accounts = acct_resp

        pnl: dict[str, Any] | None = None
        if self._pnl_has_data or (connected and (now_mono - self._last_pnl_probe) >= cooldown):
            pnl_resp = self._call({"cmd": "pnl", "refresh": False})
            if isinstance(pnl_resp, dict):
                pnl = pnl_resp
                has_acct_pnl = isinstance(pnl.get("account_pnl"), dict)
                has_pos_pnl = bool(pnl.get("positions"))
                self._pnl_has_data = has_acct_pnl or has_pos_pnl
                if not self._pnl_has_data:
                    self._last_pnl_probe = now_mono
            else:
                self._pnl_has_data = False
                self._last_pnl_probe = now_mono

        broker_row = _extract_broker_snapshot_row(health, ts_dt)
        account_rows = _extract_account_snapshot_rows(accounts, pnl, ts_dt)
        position_rows = (
            _extract_position_snapshot_rows(positions, ts_dt)
            if isinstance(positions, list)
            else []
        )
        order_rows = (
            [_extract_order_row(o, ts_dt) for o in orders if isinstance(o, dict)]
            if isinstance(orders, list)
            else []
        )
        exec_rows = (
            [
                row
                for e in executions
                if isinstance(e, dict) and (row := _extract_execution_row(e, ts_dt)) is not None
            ]
            if isinstance(executions, list)
            else []
        )

        try:
            self._storage.write_snapshot(
                broker_row, account_rows, position_rows, order_rows, exec_rows
            )
            with self.metrics._lock:
                self.metrics.db_connected = True
                self.metrics.snapshots_written += 1
        except Exception as exc:
            with self.metrics._lock:
                self.metrics.db_connected = False
                self.metrics.write_errors += 1
            LOGGER.warning("failed to persist broker snapshot: %s", exc)
            return False

        if (
            self._config.snapshot_retention_days > 0
            and (now_mono - self._last_prune) >= 3600.0
        ):
            self._last_prune = now_mono
            cutoff = ts_dt - timedelta(days=self._config.snapshot_retention_days)
            try:
                deleted = self._storage.prune_snapshots(cutoff)
                with self.metrics._lock:
                    self.metrics.pruned_rows += deleted
                if deleted:
                    LOGGER.info("pruned %d snapshot rows older than %s", deleted, cutoff.isoformat())
            except Exception as exc:
                LOGGER.warning("snapshot retention prune failed: %s", exc)

        return True

    def _snapshot_loop(self) -> None:
        while not self._stop_event.is_set():
            self.record_snapshot_once()
            self._stop_event.wait(self._config.snapshot_interval_seconds)

    def _event_loop(self) -> None:
        backoff = 1.0
        subscribe_line = (
            json.dumps(
                {"cmd": "subscribe", "topics": list(self._config.topics)},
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

                sock.settimeout(2.0)
                with self.metrics._lock:
                    self.metrics.event_stream_connected = True
                backoff = 1.0
                LOGGER.info(
                    "recorder subscribed to broker event stream topics=%s",
                    ",".join(self._config.topics),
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
                    if not isinstance(event, dict) or "event" not in event:
                        continue
                    self._persist_event(event)
            except (OSError, IpcError, json.JSONDecodeError) as exc:
                if not self._stop_event.is_set():
                    LOGGER.warning(
                        "recorder event stream disconnected: %s (retry_in=%.1fs)", exc, backoff
                    )
            finally:
                with self.metrics._lock:
                    self.metrics.event_stream_connected = False
                with self._socket_lock:
                    if self._active_socket is sock:
                        self._active_socket = None
                if sock is not None:
                    try:
                        sock.close()
                    except OSError:
                        pass

            if not self._stop_event.is_set():
                self._stop_event.wait(backoff)
                backoff = min(backoff * 2.0, 30.0)

    def _persist_event(self, event: dict[str, Any]) -> None:
        now_dt = _utc_now()
        event_row = _extract_event_row(event, now_dt)
        topic = event_row["topic"]
        raw_data = event.get("data") if isinstance(event.get("data"), dict) else {}
        try:
            self._storage.write_event(event_row, topic, raw_data, now_dt)
            with self.metrics._lock:
                self.metrics.db_connected = True
                self.metrics.events_written += 1
        except Exception as exc:
            with self.metrics._lock:
                self.metrics.db_connected = False
                self.metrics.write_errors += 1
            LOGGER.warning("failed to persist event topic=%s: %s", topic, exc)


def make_handler(metrics: RecorderMetrics) -> type[BaseHTTPRequestHandler]:
    class RecorderHandler(BaseHTTPRequestHandler):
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
                body = metrics.render().encode("utf-8")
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

    return RecorderHandler


def main() -> None:
    config = RecorderConfig.from_env()
    logging.basicConfig(
        level=getattr(logging, config.log_level, logging.INFO),
        format="%(asctime)s %(levelname)s %(name)s: %(message)s",
    )

    storage = build_storage(config)
    recorder = BrokerRecorder(config, storage)
    server = ThreadingHTTPServer((config.host, config.port), make_handler(recorder.metrics))
    server.daemon_threads = True

    def _shutdown(signum: int, _frame: Any) -> None:
        LOGGER.info("received signal %s, shutting down", signum)
        threading.Thread(target=server.shutdown, daemon=True).start()

    signal.signal(signal.SIGTERM, _shutdown)
    signal.signal(signal.SIGINT, _shutdown)

    recorder.start()
    LOGGER.info(
        "t1x broker recorder listening on http://%s:%d/metrics (socket=%s)",
        config.host,
        config.port,
        config.socket_path,
    )
    try:
        server.serve_forever()
    finally:
        recorder.stop()
        server.server_close()


if __name__ == "__main__":
    main()
