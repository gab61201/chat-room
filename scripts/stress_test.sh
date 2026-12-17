#!/usr/bin/env bash
set -euo pipefail

# One-command stress test runner:
# Builds and launches the existing chat-server in an isolated temporary
# working directory (so its ./build/chat.db never touches the repo's DB),
# runs the multi-threaded chat-bench with >= 100 concurrent connections,
# then gracefully shuts down chat-server and deletes all generated data.

HOST="${HOST:-127.0.0.1}"
PORT="${PORT:-18888}"
WORKERS="${WORKERS:-4}"
CLIENTS="${CLIENTS:-100}"
MSGS="${MSGS:-10}"
TIMEOUT_MS="${TIMEOUT_MS:-15000}"

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT_DIR"

if [[ ! -x ./build/chat-server || ! -x ./build/chat-bench ]]; then
    make build/chat-server build/chat-bench
fi

TMP_WORKDIR="$(mktemp -d /tmp/chat-stress.XXXXXX)"
mkdir -p "$TMP_WORKDIR/build"
SERVER_LOG="$TMP_WORKDIR/server.log"
SERVER_PID=""

cleanup() {
    if [[ -n "$SERVER_PID" ]] && kill -0 "$SERVER_PID" 2>/dev/null; then
        echo "[stress_test] Stopping chat-server (pid=$SERVER_PID) via SIGINT..."
        kill -INT "$SERVER_PID" 2>/dev/null || true
        wait "$SERVER_PID" 2>/dev/null || true
    fi
    rm -rf "$TMP_WORKDIR"
}
trap cleanup EXIT INT TERM

echo "[stress_test] Starting ./build/chat-server -h $HOST -p $PORT -w $WORKERS (isolated DB in $TMP_WORKDIR/build/chat.db) ..."
(
    cd "$TMP_WORKDIR"
    exec "$ROOT_DIR/build/chat-server" -h "$HOST" -p "$PORT" -w "$WORKERS"
) >"$SERVER_LOG" 2>&1 &
SERVER_PID=$!

# Wait until server prints listening message or exits early.
ready=0
for _ in $(seq 1 50); do
    if ! kill -0 "$SERVER_PID" 2>/dev/null; then
        echo "[stress_test] chat-server exited prematurely:" >&2
        cat "$SERVER_LOG" >&2
        exit 1
    fi
    if grep -q "listening on" "$SERVER_LOG" 2>/dev/null; then
        ready=1
        break
    fi
    sleep 0.1
done

if [[ "$ready" -ne 1 ]]; then
    echo "[stress_test] Timed out waiting for chat-server:" >&2
    cat "$SERVER_LOG" >&2
    exit 1
fi

echo "[stress_test] Running ./build/chat-bench -h $HOST -p $PORT -n $CLIENTS -m $MSGS -t $TIMEOUT_MS $*"
./build/chat-bench -h "$HOST" -p "$PORT" -n "$CLIENTS" -m "$MSGS" -t "$TIMEOUT_MS" "$@"
BENCH_RC=$?

echo "[stress_test] Server log summary:"
cat "$SERVER_LOG"

exit "$BENCH_RC"
