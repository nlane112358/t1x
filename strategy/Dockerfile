FROM ubuntu:24.04 AS builder

ENV DEBIAN_FRONTEND=noninteractive

RUN apt-get update && apt-get install -y --no-install-recommends \
        build-essential \
        ca-certificates \
        cmake \
        libboost-system-dev \
        libspdlog-dev \
        nlohmann-json3-dev \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /app
COPY CMakeLists.txt ./
COPY include ./include
COPY src ./src
RUN cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF \
    && cmake --build build --parallel \
    && cmake --install build --prefix /install

FROM ubuntu:24.04
ENV DEBIAN_FRONTEND=noninteractive \
    IBKRD_SOCKET=/run/ibkrd/ibkrd.sock \
    STRATEGY_NAME=sma_crossover \
    STRATEGY_CONFIG={} \
    SPDLOG_LEVEL=info

RUN apt-get update && apt-get install -y --no-install-recommends \
        ca-certificates \
        libboost-system1.83.0 \
        libspdlog1.12 \
    && rm -rf /var/lib/apt/lists/* \
    && useradd --create-home --uid 10001 --shell /usr/sbin/nologin strategy

COPY --from=builder /install/bin/strategy_runner /usr/local/bin/strategy_runner
USER strategy

ENTRYPOINT ["/usr/local/bin/strategy_runner"]
