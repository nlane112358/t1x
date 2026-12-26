FROM ubuntu:24.04 AS builder

ARG TWS_API_VERSION=1050.02
ENV DEBIAN_FRONTEND=noninteractive

RUN apt-get update && apt-get install -y --no-install-recommends \
        build-essential \
        ca-certificates \
        cmake \
        curl \
        libboost-system-dev \
        libintelrdfpmath-dev \
        libprotobuf-dev \
        libspdlog-dev \
        nlohmann-json3-dev \
        protobuf-compiler \
        unzip \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /app
RUN curl -fsSL \
      "https://interactivebrokers.github.io/downloads/twsapi_macunix.${TWS_API_VERSION}.zip" \
      -o /tmp/twsapi.zip \
    && mkdir -p /opt/ibkr-api \
    && unzip -q /tmp/twsapi.zip -d /opt/ibkr-api \
    && rm /tmp/twsapi.zip \
    && test -f /opt/ibkr-api/IBJts/source/cppclient/client/DefaultEWrapper.h

COPY CMakeLists.txt ./
COPY include ./include
COPY src ./src
RUN cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF -DTWSAPI_ROOT=/opt/ibkr-api/IBJts \
    && cmake --build build --parallel 12 \
    && cmake --install build --prefix /install

FROM ubuntu:24.04
ENV DEBIAN_FRONTEND=noninteractive \
    IBKR_ADDR=127.0.0.1:4002 \
    IBKR_CLIENT_ID=1 \
    IBKRD_SOCKET=/run/ibkrd/ibkrd.sock \
    SPDLOG_LEVEL=info \
    ALLOW_TRADING=false \
    READ_ONLY_API=yes \
    RISK_MAX_ORDER_NOTIONAL=25000 \
    RISK_MAX_POSITION_SIZE=1000 \
    RISK_MAX_DAILY_DRAWDOWN=2000 \
    RISK_MAX_DAILY_DRAWDOWN_PCT=0.05

RUN apt-get update && apt-get install -y --no-install-recommends \
        ca-certificates \
        libboost-system1.83.0 \
        libprotobuf32t64 \
        libspdlog1.12 \
        socat \
    && rm -rf /var/lib/apt/lists/* \
    && useradd --create-home --uid 10001 --shell /usr/sbin/nologin broker \
    && mkdir -p /run/ibkrd \
    && chown broker:broker /run/ibkrd \
    && chmod 0750 /run/ibkrd

COPY --from=builder /install/bin/broker /usr/local/bin/broker
USER broker

HEALTHCHECK --interval=30s --timeout=5s --start-period=10s --retries=3 \
    CMD printf '{"cmd":"health"}\n' | socat -t 3 -T 3 - "UNIX-CONNECT:${IBKRD_SOCKET:-/run/ibkrd/ibkrd.sock}" | grep -q '"ok":true'

ENTRYPOINT ["/usr/local/bin/broker"]
