#!/usr/bin/env bash
set -euo pipefail

: "${TWS_USERID:?TWS_USERID must be set}"
: "${TWS_PASSWORD:?TWS_PASSWORD must be set}"

if [[ "${TRADING_MODE}" == "live" ]]; then
    IB_PORT=4001
    RELAY_PORT=4003
else
    IB_PORT=4002
    RELAY_PORT=4004
fi

RUNTIME_INI="/tmp/ibc-config.ini"
umask 077
cat > "${RUNTIME_INI}" <<CFG
IbLoginId=${TWS_USERID}
IbPassword=${TWS_PASSWORD}
TradingMode=${TRADING_MODE}
ReadOnlyApi=${READ_ONLY_API}
AcceptIncomingConnectionAction=accept
AcceptNonBrokerageAccountWarning=yes
ExistingSessionDetectedAction=primary
AutoRestartTime=${AUTO_RESTART_TIME}
SecondFactorAuthenticationTimeoutAction=restart
ReloginAfterSecondFactorAuthenticationTimeout=yes
CFG

if ! grep -q '^TimeZone=' /home/trader/Jts/jts.ini; then
    sed -i "/^\[Logon\]/a TimeZone=${TIME_ZONE}" /home/trader/Jts/jts.ini
fi

cleanup() {
    rm -f "${RUNTIME_INI}"
    kill $(jobs -p) 2>/dev/null || true
}
trap cleanup EXIT INT TERM

rm -f /tmp/.X1-lock
Xvfb "${DISPLAY}" -screen 0 1024x768x16 -ac -nolisten tcp &
sleep 1

if [[ -n "${VNC_PASSWORD:-}" ]]; then
    x11vnc -display "${DISPLAY}" -passwd "${VNC_PASSWORD}" \
        -forever -shared -rfbport 5900 -quiet &
fi

socat "TCP-LISTEN:${RELAY_PORT},fork,reuseaddr" "TCP:127.0.0.1:${IB_PORT}" &

exec /home/trader/ibc/scripts/ibcstart.sh "${IBG_MAJOR}" -g \
    --tws-path="/home/trader/Jts" \
    --tws-settings-path="/home/trader/Jts" \
    --ibc-path="/home/trader/ibc" \
    --ibc-ini="${RUNTIME_INI}" \
    --java-path="/home/trader/Jts/ibgateway/${IBG_MAJOR}/jre/bin" \
    --mode="${TRADING_MODE}"
