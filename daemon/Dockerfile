FROM rust:1.100-slim-bookworm AS builder
WORKDIR /src

# cache dependency compilation separately from src/ changes
COPY Cargo.toml Cargo.lock ./
RUN mkdir src && echo "fn main() {}" > src/main.rs \
    && cargo build --release \
    && rm -rf src

COPY src ./src
RUN touch src/main.rs && cargo build --release

FROM debian:bookworm-slim
RUN useradd --uid 10001 --no-create-home --shell /usr/sbin/nologin trader
COPY --from=builder /src/target/release/ibkr-daemon /usr/local/bin/ibkr-daemon

USER trader
# Exec-from ENTRYPOINT so Docker's SIGTERM reaches your signal-hook handler directly 
ENTRYPOINT ["/usr/local/bin/ibkr-daemon"]