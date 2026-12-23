# IBKR broker daemon

A small Rust daemon that maintains a connection to Interactive Brokers Gateway,
caches account positions, and exposes a newline-delimited JSON API over a Unix
domain socket. The Compose setup runs the daemon beside a self-hosted IB Gateway.

## Run with Docker Compose

1. Copy the example environment file and fill in the IBKR credentials:

   ```sh
   cp .env.example .env
   ```

2. Pin the IB Gateway installer. Run `make sha`, then put the printed hash in
   `IBG_SHA256` in `.env`. The gateway image build checks this hash.
3. Start the services:

   ```sh
   make up
   ```

The default mode is paper trading with the API set to read-only. The broker
connects to the gateway at `ib-gateway:4004`. Use `make logs` to follow service
logs and `make down` to stop the stack.

The Makefile provides container commands for common queries:

```sh
make health
make positions
make refresh
make time
```

## IPC API

The daemon listens on `/tmp/ibkrd.sock` by default. Each request is one JSON
object followed by a newline; each response is one JSON object followed by a
newline.

| Request | Result |
| --- | --- |
| `{"cmd":"health"}` | Connection state, server version, position count, and last error |
| `{"cmd":"positions"}` | Cached positions |
| `{"cmd":"refresh"}` | Refresh positions from IB Gateway |
| `{"cmd":"server_time"}` | IB Gateway server time |

For a broker running directly on the host, `socat` can send a request:

```sh
printf '%s\n' '{"cmd":"health"}' | socat - UNIX-CONNECT:/tmp/ibkrd.sock
```

The query targets use the socket inside the broker container by default. Set
`LOCAL=1` to query a broker running on the host; `socat` must be installed there.

## Run locally

Install Rust and make sure an IB Gateway API endpoint is reachable, then start
the daemon:

```sh
make run
```

Override settings through the environment, for example:

```sh
IBKR_ADDR=127.0.0.1:4002 IBKR_CLIENT_ID=1 make run
```

Useful development targets include `make test`, `make fmt`, and `make lint`.
