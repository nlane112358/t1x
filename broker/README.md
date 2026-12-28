# IBKR broker daemon

A C++23 daemon built on the Interactive Brokers TWS API that maintains a
connection to IB Gateway, keeps live portfolio positions in memory, and exposes
a newline-delimited JSON API over a Unix domain socket. The Compose setup runs
the daemon beside a self-hosted IB Gateway.

## Architecture

```mermaid
flowchart LR
    Clients["Clients (strategy_runner, exporter, recorder, socat)"] <-->|"NDJSON over Unix Socket (0660, GID 10001)"| Sock["/run/ibkrd/ibkrd.sock (ibkrd-run volume)"]

    subgraph Daemon["broker (C++23 Daemon)"]
        Sock <--> IPC["IpcServer (Boost.Asio io_context, 64 KiB line limit)"]
        IPC -->|"cached reads"| State["WatchState (shared_mutex snapshots)"]
        IPC -->|"async commands"| Q["CommandQueue (bounded, 128)"]
        IPC <-->|"subscribe streams"| Bus["EventBus (1024/subscriber)"]

        Q --> TWS["TwsSession (DefaultEWrapper worker thread)"]
        TWS -->|"updates"| State
        TWS -->|"publishes"| Bus
        TWS <--> Risk["RiskEngine (pre-trade & kill-switch)"]
        TWS <--> Pacing["PacingTracker (rate & line caps)"]
    end

    TWS <-->|"TCP :4004 (ibkr network)"| GW["ib-gateway (service_healthy)"]
    GW <--> IBKR["IBKR Servers"]
```

## Run with Docker Compose

1. Copy the example environment file and fill in the IBKR credentials:

   ```sh
   cp .env.example .env
   ```

2. Pin the IB Gateway installer. Run `make sha`, then put the printed hash in
   `IBG_SHA256` in `.env`. The gateway image build verifies this hash.
3. Start the services:

   ```sh
   make up
   ```

The default mode is paper trading with the API set to read-only. The `broker`
service waits for `ib-gateway` to report healthy (`condition: service_healthy`)
and connects to `ib-gateway:4004`. Its own container `HEALTHCHECK` sends
`{"cmd":"health"}` over the IPC socket to verify the event loop is responsive.
Use `make logs` to follow service logs and `make down` to stop the stack.

The Makefile provides container commands for common queries:

```sh
make health
make positions
make refresh
make time
```

## Shared IPC Socket

In Docker Compose, the daemon listens on `/run/ibkrd/ibkrd.sock`, backed by the
named volume `ibkrd-run`. The directory is created as `broker:broker`
(UID/GID `10001`, mode `0750`) and the socket is `0660`.

- Other Compose services can connect by mounting `ibkrd-run:/run/ibkrd` and
  running with access to GID `10001`.
- For direct host access, replace the named volume with a bind mount (for
  example `./run:/run/ibkrd`) owned by UID/GID `10001`.

## IPC API

Each request is one JSON object followed by a newline (maximum line size:
64 KiB; oversized lines receive an error response and the connection is closed).
Each response is one JSON object followed by a newline.

| Request | Result |
| --- | --- |
| `{"cmd":"health"}` | Connection state, server version, live position count, and last error |
| `{"cmd":"positions"}` | Live cached positions keyed by `(account, con_id)` |
| `{"cmd":"refresh"}` | Re-sync positions from IB Gateway and return the snapshot |
| `{"cmd":"server_time"}` | IB Gateway server time |

Positions are subscribed via `reqPositions()`, keyed by `(account, con_id)`, and
updated continuously in `WatchState` as `position()` callbacks arrive (a
position quantity of `0` removes the entry). Each position object contains:

```json
{
  "account": "DU123456",
  "con_id": 265598,
  "symbol": "AAPL",
  "sec_type": "STK",
  "exchange": "NASDAQ",
  "currency": "USD",
  "position": 100.0,
  "avg_cost": 185.25
}
```

For a broker running directly on the host, `socat` can send a request:

```sh
printf '%s\n' '{"cmd":"health"}' | socat - UNIX-CONNECT:/tmp/ibkrd.sock
```

The query targets default to `/run/ibkrd/ibkrd.sock` inside the `broker`
container. Set `LOCAL=1` to query a broker running on the host at
`/tmp/ibkrd.sock` (`socat` must be installed there).

### Request and Event Flow

```mermaid
sequenceDiagram
    participant C as IPC Client
    participant IPC as IpcServer
    participant S as WatchState
    participant Q as CommandQueue
    participant T as TwsSession
    participant B as EventBus
    participant G as ib-gateway 4004

    Note over C,S: Cached Snapshot Read
    C->>IPC: health / positions
    IPC->>S: snapshot()
    S-->>IPC: DaemonSnapshot
    IPC-->>C: ok JSON + newline

    Note over C,G: Live Broker Command RPC
    C->>IPC: refresh / server_time
    IPC->>Q: push command + OneShotSlot
    Q->>T: dequeue command
    T->>G: TWS API request
    G-->>T: callback response
    T-->>IPC: resolve OneShotSlot
    IPC-->>C: ok JSON + newline

    Note over C,B: Streaming Subscription
    C->>IPC: subscribe (topics, symbols)
    IPC->>B: subscribe()
    IPC-->>C: ok (subscribed true, topics)
    loop Until unsubscribe or disconnect
        T->>B: publish(topic, data, symbol)
        B-->>IPC: wake and drain queue
        IPC-->>C: NDJSON event line or subscriber_lag if dropped
    end
```

## Run locally and test

Required dependencies for the core IPC library and tests:

- CMake >= 3.25 and a C++23 compiler
- Boost >= 1.81 (`system` / Asio headers)
- `nlohmann-json` >= 3.10
- `spdlog`
- GoogleTest (`libgtest-dev` on Ubuntu, `googletest` via Homebrew)

Additional dependencies to build the `broker` daemon binary:

- Protobuf and `protoc`
- Intel RDFP Math Library (`libintelrdfpmath-dev`)
- Unpacked IBKR TWS API SDK passed via `TWSAPI_ROOT` (defaults to `~/IBJts`)

Run the C++ unit and integration tests (no TWS API SDK required):

```sh
make test
```

Start the broker locally against an existing IB Gateway endpoint:

```sh
IBKR_ADDR=127.0.0.1:4002 IBKR_CLIENT_ID=1 SPDLOG_LEVEL=info make run
```

Useful environment variables:

| Variable | Default | Purpose |
| --- | --- | --- |
| `IBKR_ADDR` | `127.0.0.1:4002` (`ib-gateway:4004` in Compose) | IB Gateway `host:port` |
| `IBKR_CLIENT_ID` | `1` | TWS API client ID |
| `IBKRD_SOCKET` | `/tmp/ibkrd.sock` (`/run/ibkrd/ibkrd.sock` in Compose) | Unix socket path |
| `SPDLOG_LEVEL` | `info` | Log level (`trace`, `debug`, `info`, `warn`, `error`) |
