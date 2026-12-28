-- Canonical PostgreSQL schema for t1x broker persistence.
-- Loaded automatically by Postgres on first boot (/docker-entrypoint-initdb.d)
-- and applied idempotently by broker-recorder on startup.

CREATE TABLE IF NOT EXISTS broker_snapshots (
    ts TIMESTAMPTZ NOT NULL DEFAULT NOW(),
    connected BOOLEAN NOT NULL,
    server_version INTEGER,
    next_order_id BIGINT,
    default_account TEXT,
    position_count INTEGER NOT NULL DEFAULT 0,
    account_count INTEGER NOT NULL DEFAULT 0,
    open_order_count INTEGER NOT NULL DEFAULT 0,
    execution_count INTEGER NOT NULL DEFAULT 0,
    subscriber_count INTEGER NOT NULL DEFAULT 0,
    trading_enabled BOOLEAN,
    allow_trading BOOLEAN,
    read_only_api BOOLEAN,
    kill_switch_tripped BOOLEAN,
    kill_switch_reason TEXT,
    last_daily_pnl DOUBLE PRECISION,
    last_net_liquidation DOUBLE PRECISION,
    messages_last_1s INTEGER,
    historical_last_10m INTEGER,
    active_mkt_data_lines INTEGER,
    active_tick_by_tick_lines INTEGER,
    active_bar_streams INTEGER,
    pacing_violations BIGINT,
    cooldown_remaining_ms BIGINT,
    last_error TEXT
);

CREATE INDEX IF NOT EXISTS idx_broker_snapshots_ts
    ON broker_snapshots (ts DESC);

CREATE TABLE IF NOT EXISTS account_snapshots (
    ts TIMESTAMPTZ NOT NULL DEFAULT NOW(),
    account TEXT NOT NULL,
    base_currency TEXT,
    net_liquidation DOUBLE PRECISION,
    buying_power DOUBLE PRECISION,
    available_funds DOUBLE PRECISION,
    init_margin_req DOUBLE PRECISION,
    maint_margin_req DOUBLE PRECISION,
    excess_liquidity DOUBLE PRECISION,
    gross_position_value DOUBLE PRECISION,
    total_cash_value DOUBLE PRECISION,
    cash_by_currency JSONB NOT NULL DEFAULT '{}'::jsonb,
    daily_pnl DOUBLE PRECISION,
    unrealized_pnl DOUBLE PRECISION,
    realized_pnl DOUBLE PRECISION,
    source_updated_at TIMESTAMPTZ,
    PRIMARY KEY (ts, account)
);

CREATE INDEX IF NOT EXISTS idx_account_snapshots_account_ts
    ON account_snapshots (account, ts DESC);

CREATE TABLE IF NOT EXISTS position_snapshots (
    ts TIMESTAMPTZ NOT NULL DEFAULT NOW(),
    account TEXT NOT NULL,
    con_id BIGINT NOT NULL,
    symbol TEXT NOT NULL,
    sec_type TEXT,
    exchange TEXT,
    currency TEXT,
    position DOUBLE PRECISION NOT NULL,
    avg_cost DOUBLE PRECISION,
    market_value DOUBLE PRECISION,
    daily_pnl DOUBLE PRECISION,
    unrealized_pnl DOUBLE PRECISION,
    realized_pnl DOUBLE PRECISION,
    PRIMARY KEY (ts, account, con_id)
);

CREATE INDEX IF NOT EXISTS idx_position_snapshots_symbol_ts
    ON position_snapshots (symbol, ts DESC);

CREATE INDEX IF NOT EXISTS idx_position_snapshots_ts
    ON position_snapshots (ts DESC);

CREATE TABLE IF NOT EXISTS orders (
    client_id INTEGER NOT NULL DEFAULT 0,
    order_id BIGINT NOT NULL,
    perm_id BIGINT,
    parent_id BIGINT,
    client_order_id TEXT,
    account TEXT,
    con_id BIGINT,
    symbol TEXT,
    sec_type TEXT,
    exchange TEXT,
    currency TEXT,
    action TEXT,
    order_type TEXT,
    total_quantity DOUBLE PRECISION,
    limit_price DOUBLE PRECISION,
    stop_price DOUBLE PRECISION,
    tif TEXT,
    status TEXT,
    filled DOUBLE PRECISION,
    remaining DOUBLE PRECISION,
    avg_fill_price DOUBLE PRECISION,
    last_fill_price DOUBLE PRECISION,
    why_held TEXT,
    warning_text TEXT,
    is_bracket_exit_leg BOOLEAN NOT NULL DEFAULT FALSE,
    first_seen_at TIMESTAMPTZ NOT NULL DEFAULT NOW(),
    updated_at TIMESTAMPTZ NOT NULL DEFAULT NOW(),
    raw JSONB NOT NULL DEFAULT '{}'::jsonb,
    PRIMARY KEY (client_id, order_id)
);

CREATE INDEX IF NOT EXISTS idx_orders_updated_at
    ON orders (updated_at DESC);

CREATE INDEX IF NOT EXISTS idx_orders_symbol_updated_at
    ON orders (symbol, updated_at DESC);

CREATE INDEX IF NOT EXISTS idx_orders_status
    ON orders (status);

CREATE INDEX IF NOT EXISTS idx_orders_client_order_id
    ON orders (client_order_id);

CREATE INDEX IF NOT EXISTS idx_orders_perm_id
    ON orders (perm_id)
    WHERE perm_id IS NOT NULL AND perm_id <> 0;

CREATE TABLE IF NOT EXISTS executions (
    exec_id TEXT PRIMARY KEY,
    order_id BIGINT,
    perm_id BIGINT,
    client_id INTEGER,
    client_order_id TEXT,
    account TEXT,
    con_id BIGINT,
    symbol TEXT,
    sec_type TEXT,
    exchange TEXT,
    currency TEXT,
    side TEXT,
    shares DOUBLE PRECISION,
    price DOUBLE PRECISION,
    cum_qty DOUBLE PRECISION,
    avg_price DOUBLE PRECISION,
    exchange_exec TEXT,
    exec_time TEXT,
    commission DOUBLE PRECISION,
    commission_currency TEXT,
    realized_pnl DOUBLE PRECISION,
    recorded_at TIMESTAMPTZ NOT NULL DEFAULT NOW(),
    updated_at TIMESTAMPTZ NOT NULL DEFAULT NOW(),
    raw JSONB NOT NULL DEFAULT '{}'::jsonb
);

CREATE INDEX IF NOT EXISTS idx_executions_recorded_at
    ON executions (recorded_at DESC);

CREATE INDEX IF NOT EXISTS idx_executions_symbol_recorded_at
    ON executions (symbol, recorded_at DESC);

CREATE INDEX IF NOT EXISTS idx_executions_account_recorded_at
    ON executions (account, recorded_at DESC);

CREATE TABLE IF NOT EXISTS broker_events (
    id BIGSERIAL PRIMARY KEY,
    ts TIMESTAMPTZ NOT NULL,
    seq BIGINT,
    topic TEXT NOT NULL,
    symbol TEXT,
    event_type TEXT,
    payload JSONB NOT NULL DEFAULT '{}'::jsonb
);

CREATE INDEX IF NOT EXISTS idx_broker_events_ts
    ON broker_events (ts DESC);

CREATE INDEX IF NOT EXISTS idx_broker_events_topic_ts
    ON broker_events (topic, ts DESC);

CREATE INDEX IF NOT EXISTS idx_broker_events_symbol_ts
    ON broker_events (symbol, ts DESC);
