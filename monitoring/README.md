# t1x Monitoring & Persistence (Prometheus + Grafana + PostgreSQL)

Self-contained observability and persistence stack for the `broker` daemon in
[`../broker`](../broker). It pairs:

- **`exporter/exporter.py`**: Zero-dependency Python Prometheus exporter (`:9108`)
- **`recorder/recorder.py`**: PostgreSQL persistence service (`:9109` self-metrics; also supports SQLite for local dev/tests)
- **`postgres`**: PostgreSQL 17 (`:5432`) with persistent volume `postgres-data` and schema [`db/init.sql`](db/init.sql)
- **`prometheus`**: Time-series scraping + alert rules (`:9090`) with persistent volume `prometheus-data`
- **`grafana`**: Provisioned Prometheus & PostgreSQL datasources and two dashboards (`:3000`) with persistent volume `grafana-data`

## Architecture

```mermaid
flowchart LR
    Broker["broker daemon (external)"] --- Sock["broker_ibkrd-run (/run/ibkrd/ibkrd.sock)"]

    subgraph Stack["monitoring Compose Stack"]
        Sock <-->|"cached RPC + push events"| Exp["broker-exporter (:9108)"]
        Sock <-->|"30s snapshots + audit events"| Rec["broker-recorder (:9109)"]

        Prom["prometheus (:9090)"] -->|"scrape 10s (/metrics)"| Exp
        Prom -->|"scrape 15s (/metrics)"| Rec
        Prom --- Alerts["alerts.yml (eval 15s)"]
        Prom --- PromVol[("prometheus-data")]

        Rec -->|"write snapshots, orders, executions, events"| PG["postgres (:5432, PostgreSQL 17)"]
        PG --- PgVol[("postgres-data")]

        Graf["grafana (:3000)"] -->|"t1x-broker-overview.json"| Prom
        Graf -->|"t1x-trading-history.json"| PG
        Graf --- GrafVol[("grafana-data")]
    end
```

### Metrics (`broker-exporter` -> `prometheus`)
- Queries pure in-memory broker snapshots (`health`, `positions`,
  `open_orders`/`executions` with `refresh: false`) and cached `account`/`pnl`
  (with empty-response cooldown `EMPTY_REFRESH_COOLDOWN_SECONDS=30`) so it does
  not hammer IB Gateway pacing limits.
- Subscribes to operational push events (`order_status`, `execution`,
  `commission`, `risk`, `connection`, `pnl`, `account`, `position`), omitting
  high-frequency `tick`/`bar` streams.
- Alert rules in [`prometheus/alerts.yml`](prometheus/alerts.yml) cover broker
  disconnects, kill-switch trips, pacing violations/saturation, order
  rejections, subscriber lag, drawdown warnings, and recorder/DB health.

### Database Persistence (`broker-recorder` -> `postgres`)
Runs independently of `broker-exporter` so database restarts or write errors
never interrupt Prometheus scraping or alerting.

Tables defined in [`db/init.sql`](db/init.sql):

| Table | Purpose |
| --- | --- |
| `broker_snapshots` | Periodic health, risk, kill-switch, and pacing snapshots (`SNAPSHOT_INTERVAL_SECONDS=30`) |
| `account_snapshots` | Equity, margin, buying power, cash by currency, and PnL history per account |
| `position_snapshots` | Position quantity, avg cost, market value, and PnL history per `(account, con_id)` |
| `orders` | Upserted order state keyed by `(client_id, order_id)` (preserves `first_seen_at`) |
| `executions` | Execution & commission ledger keyed by `exec_id` (late `commission` events enrich rows) |
| `broker_events` | Append-only audit log of subscribed events (default `order_status,execution,commission,risk,connection`) including full JSON payload (`reason`, `client_order_id`, IBKR error codes/messages) |

Relationships below are logical correlations (no SQL foreign-key constraints are defined in `db/init.sql`):

```mermaid
erDiagram
    broker_snapshots {
        TIMESTAMPTZ ts
        BOOLEAN connected
        INTEGER server_version
        TEXT default_account
        INTEGER position_count
        INTEGER open_order_count
        INTEGER execution_count
        BOOLEAN trading_enabled
        BOOLEAN kill_switch_tripped
        DOUBLE last_daily_pnl
        DOUBLE last_net_liquidation
        INTEGER messages_last_1s
        INTEGER historical_last_10m
        BIGINT pacing_violations
    }

    account_snapshots {
        TIMESTAMPTZ ts PK
        TEXT account PK
        TEXT base_currency
        DOUBLE net_liquidation
        DOUBLE buying_power
        DOUBLE total_cash_value
        JSONB cash_by_currency
        DOUBLE daily_pnl
        DOUBLE unrealized_pnl
        DOUBLE realized_pnl
    }

    position_snapshots {
        TIMESTAMPTZ ts PK
        TEXT account PK
        BIGINT con_id PK
        TEXT symbol
        TEXT sec_type
        TEXT currency
        DOUBLE position
        DOUBLE avg_cost
        DOUBLE market_value
        DOUBLE unrealized_pnl
        DOUBLE realized_pnl
    }

    orders {
        INTEGER client_id PK
        BIGINT order_id PK
        BIGINT perm_id
        BIGINT parent_id
        TEXT client_order_id
        TEXT account
        BIGINT con_id
        TEXT symbol
        TEXT action
        TEXT order_type
        DOUBLE total_quantity
        TEXT status
        DOUBLE filled
        DOUBLE remaining
        TIMESTAMPTZ first_seen_at
        TIMESTAMPTZ updated_at
    }

    executions {
        TEXT exec_id PK
        INTEGER client_id
        BIGINT order_id
        BIGINT perm_id
        TEXT client_order_id
        TEXT account
        BIGINT con_id
        TEXT symbol
        TEXT side
        DOUBLE shares
        DOUBLE price
        DOUBLE commission
        TEXT commission_currency
        DOUBLE realized_pnl
        TIMESTAMPTZ recorded_at
    }

    broker_events {
        BIGSERIAL id PK
        TIMESTAMPTZ ts
        BIGINT seq
        TEXT topic
        TEXT symbol
        TEXT event_type
        JSONB payload
    }

    broker_snapshots ||..o{ account_snapshots : "ts"
    account_snapshots ||..o{ position_snapshots : "ts, account"
    orders |o..o{ executions : "client_id, order_id"
    orders |o..o{ broker_events : "symbol, topic"
    executions |o..o{ broker_events : "symbol, topic"
```

Retention: `SNAPSHOT_RETENTION_DAYS=0` retains snapshot history indefinitely by
default. Setting a positive integer prunes only `broker_snapshots`,
`account_snapshots`, and `position_snapshots`; `orders` and `executions` are
never auto-pruned.

### Grafana Dashboards
1. **[`t1x-broker-overview.json`](grafana/dashboards/t1x-broker-overview.json)** (home dashboard, Prometheus): live System Health & Risk Status, Account Equity & PnL, Live Positions, Orders/Executions/Events, and IBKR Pacing/Exporter Health.
2. **[`t1x-trading-history.json`](grafana/dashboards/t1x-trading-history.json)** (PostgreSQL): historical Account Equity & Cash, Cumulative Realized PnL & Commissions, Recent Orders, Execution & Commission Ledger, Audit Log, and Snapshot Diagnostics.

## Quickstart (Docker Compose)

1. Ensure the `broker` Compose stack has been created (it creates the shared
   `ibkrd-run` Unix socket volume, usually named `broker_ibkrd-run`):

   ```sh
   docker volume ls | grep ibkrd-run
   ```

2. Optionally copy `.env.example` to `.env` to override volume name, image
   tags, bind addresses, retention, or credentials:

   ```sh
   cp .env.example .env
   ```

3. Start the stack:

   ```sh
   make up
   ```

Endpoints (bound to `127.0.0.1` by default):

- Grafana: `http://127.0.0.1:3000` (default credentials `admin` / `admin`)
- Prometheus: `http://127.0.0.1:9090`
- PostgreSQL: `127.0.0.1:5432` (default `t1x` / `t1x_dev_change_me`, DB `t1x`) — or `make psql`
- Exporter metrics: `http://127.0.0.1:9108/metrics`
- Recorder metrics: `http://127.0.0.1:9109/metrics`

## Running Locally (without Docker)

When running `broker` directly on the host with socket `/tmp/ibkrd.sock`:

```sh
make exporter
make recorder   # writes to sqlite:///./t1x_local.db by default
```

## Tests

Run exporter, recorder, schema-parity, alert, and dashboard validation tests:

```sh
make test
```

## Notes

- **Persistent volumes**: `postgres-data`, `prometheus-data`, and `grafana-data`
  persist across container restarts and upgrades.
- **Container permissions**: Both `broker-exporter` and `broker-recorder` run as
  UID/GID `10001:10001` to match the `broker` container's `/run/ibkrd` directory
  (`0750`) and socket (`0660`), with `read_only: true`, `cap_drop: [ALL]`, and
  `no-new-privileges:true`.
- **Currency units**: Grafana monetary panels default to `currencyUSD` (matching
  the broker's `USD` default). Non-USD balances remain broken out by currency in
  `t1x_broker_account_cash_by_currency`, `t1x_broker_execution_commission_sum`,
  and the SQL tables.
- **Cardinality**: Dynamic IDs (`order_id`, `client_order_id`, `exec_id`,
  `last_error`, rejection reasons) are excluded from Prometheus labels and
  persisted in PostgreSQL instead.
