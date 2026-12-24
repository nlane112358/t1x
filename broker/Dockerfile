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
RUN cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DTWSAPI_ROOT=/opt/ibkr-api/IBJts \
    && cmake --build build --parallel 2 \
    && cmake --install build --prefix /install

FROM ubuntu:24.04
ENV DEBIAN_FRONTEND=noninteractive \
    IBKR_ADDR=127.0.0.1:4002 \
    IBKR_CLIENT_ID=1 \
    IBKRD_SOCKET=/tmp/ibkrd.sock \
    SPDLOG_LEVEL=info

RUN apt-get update && apt-get install -y --no-install-recommends \
        ca-certificates \
        libboost-system1.83.0 \
        libprotobuf32t64 \
        libspdlog1.12 \
        socat \
    && rm -rf /var/lib/apt/lists/* \
    && useradd --create-home --uid 10001 --shell /usr/sbin/nologin broker

COPY --from=builder /install/bin/broker /usr/local/bin/broker
USER broker

HEALTHCHECK --interval=30s --timeout=5s --start-period=10s --retries=3 \
    CMD test -S "${IBKRD_SOCKET:-/tmp/ibkrd.sock}"

ENTRYPOINT ["/usr/local/bin/broker"]
