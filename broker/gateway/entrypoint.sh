#!/usr/bin/env bash
set -euo pipefail

: "${TWS_USERID:?TWS_USERID must be set}"
: "${TWS_PASSWORD:?TWS_PASSWORD must be set}"

case "${TRADING_MODE:-paper}" in
    live)
        IB_PORT=4001
        RELAY_PORT=4003
        ;;
    paper)
        IB_PORT=4002
        RELAY_PORT=4004
        ;;
    *)
        echo "Invalid TRADING_MODE '${TRADING_MODE}': must be 'paper' or 'live'" >&2
        exit 1
        ;;
esac

umask 077
RUNTIME_DIR="$(mktemp -d /tmp/ibc-runtime.XXXXXX)"
RUNTIME_INI="${RUNTIME_DIR}/ibc-config.ini"
VNC_PASSFILE="${RUNTIME_DIR}/vnc.passwd"
CHILD_PIDS=()
IBG_PID=""

cleanup() {
    local code=$?
    trap - EXIT INT TERM
    if [[ -n "${IBG_PID}" ]]; then
        pkill -TERM -P "${IBG_PID}" 2>/dev/null || true
        kill -TERM "${IBG_PID}" 2>/dev/null || true
        wait "${IBG_PID}" 2>/dev/null || true
    fi
    for pid in "${CHILD_PIDS[@]:-}"; do
        [[ -n "${pid}" ]] && kill -TERM "${pid}" 2>/dev/null || true
    done
    rm -rf "${RUNTIME_DIR}"
    exit "${code}"
}
trap cleanup EXIT INT TERM

cat > "${RUNTIME_INI}" <<CFG
IbLoginId=${TWS_USERID}
IbPassword=${TWS_PASSWORD}
TradingMode=${TRADING_MODE:-paper}
ReadOnlyApi=${READ_ONLY_API:-yes}
OverrideTwsApiPort=${IB_PORT}
AcceptIncomingConnectionAction=accept
AcceptNonBrokerageAccountWarning=yes
ExistingSessionDetectedAction=primary
AutoRestartTime=${AUTO_RESTART_TIME:-11:59 PM}
ReloginAfterSecondFactorAuthenticationTimeout=yes
CFG

if grep -q '^TimeZone=' /home/broker/Jts/jts.ini; then
    sed -i "s|^TimeZone=.*|TimeZone=${TIME_ZONE:-Etc/UTC}|" /home/broker/Jts/jts.ini
else
    sed -i "/^\[Logon\]/a TimeZone=${TIME_ZONE:-Etc/UTC}" /home/broker/Jts/jts.ini
fi

rm -f /tmp/.X1-lock /tmp/.X11-unix/X1
Xvfb "${DISPLAY}" -screen 0 1024x768x16 -ac -nolisten tcp &
CHILD_PIDS+=("$!")

for _ in $(seq 1 50); do
    [[ -S /tmp/.X11-unix/X1 ]] && break
    sleep 0.1
done

if [[ -n "${VNC_PASSWORD:-}" ]]; then
    x11vnc -storepasswd "${VNC_PASSWORD}" "${VNC_PASSFILE}" >/dev/null
    chmod 600 "${VNC_PASSFILE}"
    x11vnc -display "${DISPLAY}" -rfbauth "${VNC_PASSFILE}" \
        -forever -shared -rfbport 5900 -quiet &
    CHILD_PIDS+=("$!")
fi

unset TWS_USERID TWS_PASSWORD VNC_PASSWORD

socat "TCP-LISTEN:${RELAY_PORT},fork,reuseaddr" "TCP:127.0.0.1:${IB_PORT}" &
CHILD_PIDS+=("$!")

/home/broker/ibc/scripts/ibcstart.sh "${IBG_MAJOR}" -g \
    --tws-path="/home/broker/Jts" \
    --tws-settings-path="/home/broker/Jts" \
    --ibc-path="/home/broker/ibc" \
    --ibc-ini="${RUNTIME_INI}" \
    --mode="${TRADING_MODE:-paper}" \
    --on2fatimeout=restart &
IBG_PID="$!"

wait "${IBG_PID}"
