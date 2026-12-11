#!/bin/sh
# Run on the QNX Virtual Target after building with QNX SDP 8.0.
set -eu

PLATFORM=${PLATFORM:-x86_64}
BUILD_DIR=${BUILD_DIR:-"build/${PLATFORM}-debug"}
STAMP=$(date +%Y%m%d-%H%M%S)
LOG_DIR="evidence/qnx-${STAMP}"
mkdir -p "$LOG_DIR"

BROKER_PID=
EVENT_PID=
cleanup() {
    if [ -n "${EVENT_PID}" ]; then
        kill -TERM "$EVENT_PID" 2>/dev/null || true
        wait "$EVENT_PID" 2>/dev/null || true
    fi
    if [ -n "${BROKER_PID}" ]; then
        kill -TERM "$BROKER_PID" 2>/dev/null || true
        wait "$BROKER_PID" 2>/dev/null || true
    fi
}
trap cleanup EXIT HUP INT TERM

make PLATFORM="$PLATFORM" BUILD_PROFILE=debug all

"$BUILD_DIR/sensor_test" --normal > "$LOG_DIR/sensor-normal.txt" 2>&1
"$BUILD_DIR/sensor_test" --faults > "$LOG_DIR/sensor-faults.txt" 2>&1
"$BUILD_DIR/lifecycle_test" > "$LOG_DIR/lifecycle.txt" 2>&1
"$BUILD_DIR/concurrency_demo" --baseline > "$LOG_DIR/concurrency-baseline.txt" 2>&1
"$BUILD_DIR/concurrency_demo" --resolved > "$LOG_DIR/concurrency-resolved.txt" 2>&1
"$BUILD_DIR/SmartClassroom" --resolved --normal > "$LOG_DIR/smartclassroom-normal.txt" 2>&1
"$BUILD_DIR/SmartClassroom" --resolved --faults > "$LOG_DIR/smartclassroom-faults.txt" 2>&1

# Exercise the broker's QNX event-delivery path with a separate subscriber.
"$BUILD_DIR/ipc_security_broker" > "$LOG_DIR/ipc-broker-tests.txt" 2>&1 &
BROKER_PID=$!
sleep 1
"$BUILD_DIR/ipc_event_client_test" > "$LOG_DIR/ipc-event-client.txt" 2>&1 &
EVENT_PID=$!
sleep 1
"$BUILD_DIR/ipc_client_test" > "$LOG_DIR/ipc-client.txt" 2>&1
wait "$EVENT_PID"
EVENT_PID=
kill -TERM "$BROKER_PID" 2>/dev/null || true
wait "$BROKER_PID" 2>/dev/null || true
BROKER_PID=

printf 'QNX regression suite completed. Logs: %s\n' "$LOG_DIR"
printf 'Next: capture baseline/resolved/integrated .kev traces using Momentics System Profiler.\n'
