FROM debian:bookworm-slim AS builder

ARG IBG_MAJOR=1050
ARG IBC_VERSION=3.24.2
ARG IBC_SHA256=cc097ca1dfa75413a5fbe02e4743050af15f3308eb6a97c769b3cff9850c80c5

RUN apt-get update && apt-get install -y --no-install-recommends \
        ca-certificates curl unzip \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /tmp/build

RUN curl -fsSL \
      https://download2.interactivebrokers.com/installers/ibgateway/stable-standalone/ibgateway-stable-standalone-linux-x64.sh \
      -o ibgateway.sh \
    && chmod +x ibgateway.sh \
    && ./ibgateway.sh -q -dir "/opt/Jts/ibgateway/${IBG_MAJOR}"

RUN curl -fsSL \
      "https://github.com/IbcAlpha/IBC/releases/download/${IBC_VERSION}/IBCLinux-${IBC_VERSION}.zip" \
      -o ibc.zip \
    && echo "${IBC_SHA256}  ibc.zip" | sha256sum -c - \
    && mkdir -p /opt/ibc \
    && unzip -q ibc.zip -d /opt/ibc \
    && chmod +x /opt/ibc/*.sh /opt/ibc/scripts/*.sh

FROM debian:bookworm-slim

ARG IBG_MAJOR=1050
ENV IBG_MAJOR=${IBG_MAJOR} \
    DISPLAY=:1 \
    TRADING_MODE=paper \
    READ_ONLY_API=no \
    AUTO_RESTART_TIME="11:59 PM" \
    TIME_ZONE=Etc/UTC

RUN apt-get update && apt-get install -y --no-install-recommends \
        xvfb socat x11vnc fontconfig \
        libfreetype6 libxi6 libxrender1 libxtst6 \
    && rm -rf /var/lib/apt/lists/* \
    && useradd --create-home --uid 10001 --shell /bin/bash trader

COPY --from=builder --chown=trader:trader /opt/Jts /home/trader/Jts
COPY --from=builder --chown=trader:trader /opt/ibc /home/trader/ibc

COPY --chown=trader:trader jts.ini /home/trader/Jts/jts.ini
COPY --chmod=755 entrypoint.sh /usr/local/bin/entrypoint.sh

USER trader
WORKDIR /home/trader

EXPOSE 4003 4004 5900
ENTRYPOINT ["/usr/local/bin/entrypoint.sh"]
