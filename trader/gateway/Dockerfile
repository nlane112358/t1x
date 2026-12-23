FROM debian:bookworm-slim AS builder

ARG IBG_MAJOR=1050
ARG IBG_INSTALLER_URL=https://download2.interactivebrokers.com/installers/ibgateway/stable-standalone/ibgateway-stable-standalone-linux-x64.sh
ARG IBG_SHA256=""
ARG ALLOW_UNVERIFIED_IBG=0
ARG IBC_VERSION=3.24.2
ARG IBC_SHA256=cc097ca1dfa75413a5fbe02e4743050af15f3308eb6a97c769b3cff9850c80c5

RUN apt-get update && apt-get install -y --no-install-recommends \
        ca-certificates curl unzip \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /tmp/build

RUN curl -fsSL "${IBG_INSTALLER_URL}" -o ibgateway.sh \
    && if [ -n "${IBG_SHA256}" ]; then \
           echo "${IBG_SHA256}  ibgateway.sh" | sha256sum -c - ; \
       elif [ "${ALLOW_UNVERIFIED_IBG}" != "1" ]; then \
           echo "ERROR: IBG_SHA256 build arg is required to verify the IB Gateway installer." >&2; \
           echo "Downloaded SHA-256: $(sha256sum ibgateway.sh)" >&2; \
           echo "Pin IBG_SHA256 (or pass ALLOW_UNVERIFIED_IBG=1 for local dev only)." >&2; \
           exit 1; \
       fi \
    && chmod +x ibgateway.sh \
    && ./ibgateway.sh -q -dir "/opt/Jts/ibgateway/${IBG_MAJOR}" \
    && mkdir -p /usr/local/i4j_jres \
    && test -n "$(find /usr/local/i4j_jres "/opt/Jts/ibgateway/${IBG_MAJOR}" -name java -type f -executable 2>/dev/null)"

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
    READ_ONLY_API=yes \
    AUTO_RESTART_TIME="11:59 PM" \
    TIME_ZONE=Etc/UTC

RUN apt-get update && apt-get install -y --no-install-recommends \
        xvfb socat x11vnc procps fontconfig \
        libfreetype6 libxext6 libxi6 libxrender1 libxtst6 \
    && rm -rf /var/lib/apt/lists/* \
    && useradd --create-home --uid 10001 --shell /bin/bash trader \
    && mkdir -p /home/trader/Jts/logs \
    && chown -R trader:trader /home/trader/Jts

COPY --from=builder /usr/local/i4j_jres /usr/local/i4j_jres
COPY --from=builder --chown=trader:trader /opt/Jts /home/trader/Jts
COPY --from=builder --chown=trader:trader /opt/ibc /home/trader/ibc

COPY --chown=trader:trader jts.ini /home/trader/Jts/jts.ini
COPY --chmod=755 entrypoint.sh /usr/local/bin/entrypoint.sh

USER trader
WORKDIR /home/trader

EXPOSE 4003 4004 5900

HEALTHCHECK --interval=30s --timeout=5s --start-period=60s --retries=5 \
    CMD bash -c 'port=$([ "${TRADING_MODE:-paper}" = "live" ] && echo 4001 || echo 4002); exec 3<>/dev/tcp/127.0.0.1/"${port}"'

ENTRYPOINT ["/usr/local/bin/entrypoint.sh"]
