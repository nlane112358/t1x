FROM rust:1.100-slim-bookworm AS builder

WORKDIR /src

# Workspace manifests
COPY Cargo.toml Cargo.lock ./

# Workspace members
COPY engine ./engine
COPY trader ./trader

# Build the trading daemon
RUN cargo build --locked --release -p t1x-trader


FROM debian:bookworm-slim

RUN useradd --uid 10001 --no-create-home \
    --shell /usr/sbin/nologin trader

COPY --from=builder \
    /src/target/release/t1x-trader \
    /usr/local/bin/t1x-trader

USER trader

ENTRYPOINT ["/usr/local/bin/t1x-trader"]