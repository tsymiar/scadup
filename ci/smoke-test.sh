#!/usr/bin/env bash
# Two smoke checks:
#   1. Pub/Sub round trip: broker + subscriber + publisher.
#   2. Brokerless P2P round trip: e2e server + file push.
# Called by make.sh after a build, and directly by CI.
#
# Usage: ci/smoke-test.sh [build-dir] [binary-dir]
set -u

BUILD_DIR=${1:-build}
BIN_DIR=${2:-$BUILD_DIR/test}
# Absolute: the test itself runs from a private working directory
case "$BUILD_DIR" in /*) ;; *) BUILD_DIR="$PWD/$BUILD_DIR" ;; esac
case "$BIN_DIR" in /*) ;; *) BIN_DIR="$PWD/$BIN_DIR" ;; esac
TOPIC=1234 # parsed as hex by the tool: 0x1234
PAYLOAD="smoke-test-$$"
UNI_PAYLOAD="unicast-test-$$"
SUB_DST=0x050010ac
E2E_FILE_NAME="e2e-file.txt"
E2E_FILE_DATA="e2e-file-data-$$"

# Locate the tool: the layout depends on the generator -- Visual Studio nests
# it under Release/, Ninja and Make do not. Try the known layouts, then search.
EXE=""
for candidate in "$BIN_DIR/scadup.exe" "$BIN_DIR/Release/scadup.exe"; do
    if [ -x "$candidate" ]; then EXE="$candidate"; break; fi
done
if [ -z "$EXE" ]; then
    found=$(find "$BUILD_DIR" -name scadup.exe -type f 2>/dev/null | head -1)
    [ -n "$found" ] && EXE="$found"
fi
if [ -z "$EXE" ]; then
    echo "smoke: scadup.exe not found under $BUILD_DIR:"
    find "$BUILD_DIR" -name "*.exe" -type f 2>/dev/null | head -5
    exit 1
fi

# GNU timeout is unavailable on stock macOS; degrade gracefully there.
TIMEOUT=""
if command -v timeout >/dev/null 2>&1; then TIMEOUT="timeout 30"; fi

# Private dir with a loopback cfg: the repo's own cfg may point at a LAN
# broker, and random ports keep leftover servers from breaking the run.
WORK=$(mktemp -d)
LOG_DIR="$WORK/log"
mkdir -p "$LOG_DIR"
PORT=$(( 20000 + RANDOM % 20000 ))
E2E_PORT=$(( 40000 + RANDOM % 20000 ))
printf 'IP=127.0.0.1\nPORT=%s\n' "$PORT" > "$WORK/scadup.cfg"
trap 'rm -rf "$WORK"' EXIT

cd "$WORK" || { echo "smoke: cannot enter $WORK"; exit 1; }

# --- Pub/Sub regression -------------------------------------------------------
"$EXE" 1 >"$LOG_DIR/broker.log" 2>&1 &
BROKER=$!
disown "$BROKER" 2>/dev/null || true

READY=0
for _ in $(seq 1 50); do
    kill -0 "$BROKER" 2>/dev/null || break
    if (exec 3<>"/dev/tcp/127.0.0.1/$PORT") 2>/dev/null; then
        READY=1
        break
    fi
    sleep 0.1
done
if [ "$READY" -eq 1 ]; then
    for _ in $(seq 1 10); do
        kill -0 "$BROKER" 2>/dev/null || { READY=0; break; }
        sleep 0.1
    done
fi
if [ "$READY" -ne 1 ]; then
    echo "smoke: FAILED, broker did not start on port $PORT:"
    cat "$LOG_DIR/broker.log" 2>/dev/null || true
    kill "$BROKER" 2>/dev/null
    exit 1
fi

"$EXE" 2 "$TOPIC" "$SUB_DST" >"$LOG_DIR/subscriber.log" 2>&1 &
SUBSCRIBER=$!
sleep 1

OUT=$($TIMEOUT "$EXE" 3 "$TOPIC" "$PAYLOAD" 2>&1)
echo "$OUT"
UNI_OUT=$($TIMEOUT "$EXE" 3 "$TOPIC" "$UNI_PAYLOAD" "$SUB_DST" 2>&1)
echo "$UNI_OUT"

# --- Brokerless P2P check -----------------------------------------------------
"$EXE" 4 server "$E2E_PORT" >"$LOG_DIR/e2e-server.log" 2>&1 &
E2E_SERVER=$!
READY=0
for _ in $(seq 1 50); do
    kill -0 "$E2E_SERVER" 2>/dev/null || break
    if (exec 3<>"/dev/tcp/127.0.0.1/$E2E_PORT") 2>/dev/null; then
        READY=1
        break
    fi
    sleep 0.1
done
if [ "$READY" -ne 1 ]; then
    echo "smoke: FAILED, e2e server did not start on port $E2E_PORT:"
    cat "$LOG_DIR/e2e-server.log" 2>/dev/null || true
    kill "$E2E_SERVER" 2>/dev/null
    exit 1
fi

printf '%s\n' "$E2E_FILE_DATA" > "$WORK/$E2E_FILE_NAME"
PUSH_OUT=$($TIMEOUT "$EXE" 5 "127.0.0.1:$E2E_PORT" push "$E2E_FILE_NAME" 2>&1)
echo "$PUSH_OUT"

# Stop the broker and the P2P server, then wait for buffered logs to flush.
kill "$BROKER" 2>/dev/null
kill "$E2E_SERVER" 2>/dev/null
for PID in "$SUBSCRIBER" "$E2E_SERVER"; do
    for _ in $(seq 1 50); do
        kill -0 "$PID" 2>/dev/null || break
        sleep 0.1
    done
    kill -0 "$PID" 2>/dev/null && kill -9 "$PID" 2>/dev/null
    wait "$PID" 2>/dev/null
done

echo "--- subscriber log ---"
cat "$LOG_DIR/subscriber.log" 2>/dev/null || true
echo "--- e2e server log ---"
cat "$LOG_DIR/e2e-server.log" 2>/dev/null || true

STATUS=0
if ! echo "$OUT" | grep -q "delivered to 1 subscriber"; then
    echo "smoke: FAILED, no delivery report from the publisher"
    STATUS=1
fi
if ! echo "$UNI_OUT" | grep -q "delivered to 1 subscriber"; then
    echo "smoke: FAILED, unicast did not reach the target subscriber"
    STATUS=1
fi
if ! grep -q "$PAYLOAD" "$LOG_DIR/subscriber.log" 2>/dev/null; then
    echo "smoke: FAILED, subscriber never logged the payload"
    STATUS=1
fi
if ! grep -q "$UNI_PAYLOAD" "$LOG_DIR/subscriber.log" 2>/dev/null; then
    echo "smoke: FAILED, subscriber never logged the unicast payload"
    STATUS=1
fi
if ! echo "$PUSH_OUT" | grep -q "e2e event=4"; then
    echo "smoke: FAILED, no e2e completion event from the push sender"
    STATUS=1
fi
if ! cmp -s "$WORK/$E2E_FILE_NAME" "$WORK/e2e-file-1.txt"; then
    echo "smoke: FAILED, e2e server saved a different file"
    STATUS=1
fi
if [ "$STATUS" -ne 0 ]; then
    echo "--- broker log ---"
    cat "$LOG_DIR/broker.log" 2>/dev/null || true
else
    echo "smoke: OK (Pub/Sub delivered; brokerless e2e file push)"
fi
exit "$STATUS"
