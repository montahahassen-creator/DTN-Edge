#!/usr/bin/env bash
# End-to-end demo: start a fake upstream, run the daemon, inject messages,
# then print delivery statistics.
#
#   ./scripts/demo.sh            # MQTT (default)
#   ./scripts/demo.sh http
#   ./scripts/demo.sh tcp
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
TRANSPORT="${1:-mqtt}"
CMAKE_BIN="${CMAKE:-cmake}"
BUILD="${BUILD_DIR:-$ROOT/build}"
SOCK="/tmp/dtn_edge_demo.sock"
DB="/tmp/dtn_edge_demo.db"
LOG="/tmp/dtn_edge_demo.log"

SERVER_PID=""
DTN_PID=""

cleanup() {
    if [ -n "$DTN_PID" ]; then kill "$DTN_PID" 2>/dev/null || true; fi
    if [ -n "$SERVER_PID" ]; then kill "$SERVER_PID" 2>/dev/null || true; fi
    rm -f "$SOCK" "$DB" "$DB-wal" "$DB-shm"
}
trap cleanup EXIT

rm -f "$DB" "$DB-wal" "$DB-shm" "$SOCK"

if [ "${SKIP_BUILD:-0}" != "1" ]; then
    echo "== build =="
    # CMAKE_ARGS is intentionally word-split (e.g. CMAKE_ARGS="-DCMAKE_BUILD_TYPE=Debug").
    # shellcheck disable=SC2086
    "$CMAKE_BIN" -S "$ROOT" -B "$BUILD" ${CMAKE_ARGS:-} >/dev/null
    "$CMAKE_BIN" --build "$BUILD" -j >/dev/null
fi

echo "== start fake upstream ($TRANSPORT) =="
case "$TRANSPORT" in
    mqtt)
        python3 "$ROOT/scripts/fake_mqtt_broker.py" --port 1883 &
        SERVER_PID=$!
        ;;
    http)
        python3 "$ROOT/scripts/fake_http_server.py" &
        SERVER_PID=$!
        ;;
    tcp)
        python3 "$ROOT/scripts/fake_tcp_server.py" &
        SERVER_PID=$!
        ;;
    *)
        echo "usage: $0 [mqtt|http|tcp]" >&2
        exit 1
        ;;
esac
sleep 1

echo "== start dtn_edge =="
DTN_EDGE_SOCKET="$SOCK" \
DTN_EDGE_DB_PATH="$DB" \
DTN_EDGE_PROTOCOLS="$TRANSPORT" \
    "$BUILD/dtn_edge" >"$LOG" 2>&1 &
DTN_PID=$!
sleep 1

echo "== inject messages =="
python3 "$ROOT/scripts/send_message.py" --socket "$SOCK" "temperature=21.5"
python3 "$ROOT/scripts/send_message.py" --socket "$SOCK" "humidity=55"

sleep 3

echo "== delivery report =="
python3 "$ROOT/scripts/report.py" "$DB"

echo
echo "daemon log: $LOG"
