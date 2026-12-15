#!/usr/bin/env bash
#
# Start eugraph-server, run the web-console HTTP/WebSocket integration tests,
# stop the server, and preserve the log on failure.
#
# Usage: scripts/run-web-console-tests.sh <server> <pytest> <test-script>
set -euo pipefail

SERVER="${1:?server binary required}"
PYTEST="${2:?pytest binary required}"
TEST_SCRIPT="${3:?test script required}"

WEB_PORT="${WEB_PORT:-17474}"
BOLT_PORT="${BOLT_PORT:-17694}"
THRIFT_PORT="${THRIFT_PORT:-19094}"
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# Keep the WT data directory on disk: /tmp is often tmpfs, which makes WiredTiger
# fail with misleading "empty result / commit failed" errors.
WORK_DIR="${WORK_DIR:-${ROOT}/build/web-console-test-$$}"
LOG_FILE="${WORK_DIR}/web-server.log"

# util-linux 的 setsid 在 macOS 上不存在：没有它时直接后台启动，
# 清理阶段对进程组的 kill 会失败并回退到普通 kill（见 cleanup）。
# 必须 exec：这样 `$!` 才是实际的 server PID，而不是后台函数子 shell。
start_detached() {
    if command -v setsid >/dev/null 2>&1; then
        exec setsid "$@"
    else
        exec "$@"
    fi
}

cleanup() {
    local rc=$?
    if [[ -n "${SERVER_PID:-}" ]]; then
        # Signal the whole process group even if the leader has already exited;
        # a lingering child could still hold or recreate files in the data dir.
        kill -TERM -- "-$SERVER_PID" 2>/dev/null || kill -TERM "$SERVER_PID" 2>/dev/null || true
        for _ in $(seq 1 10); do
            kill -0 "$SERVER_PID" 2>/dev/null || break
            sleep 1
        done
        if kill -0 "$SERVER_PID" 2>/dev/null; then
            kill -KILL -- "-$SERVER_PID" 2>/dev/null || kill -KILL "$SERVER_PID" 2>/dev/null || true
        fi
        # Reap the server before removing its WiredTiger data directory so a
        # just-killed process can't race with rm -rf.
        wait "$SERVER_PID" 2>/dev/null || true
    fi
    if [[ "$rc" -eq 0 ]]; then
        rm -rf "$WORK_DIR"
    else
        echo "[web] test failed (rc=$rc); preserving ${WORK_DIR} (server log ${LOG_FILE})" >&2
        if [[ -f "$LOG_FILE" ]]; then
            echo "----- ${LOG_FILE} (tail -60) -----" >&2
            tail -60 "$LOG_FILE" >&2
        fi
    fi
    exit "$rc"
}
trap cleanup EXIT

mkdir -p "$WORK_DIR"

start_detached "$SERVER" \
    --thrift-port "$THRIFT_PORT" \
    --bolt-port "$BOLT_PORT" \
    --web-port "$WEB_PORT" \
    --web-bind 127.0.0.1 \
    --data-dir "$WORK_DIR/data" \
    > "$LOG_FILE" 2>&1 &
SERVER_PID=$!

ready=0
for _ in $(seq 1 "${EUGRAPH_TEST_READY_TIMEOUT:-60}"); do
    if ! kill -0 "$SERVER_PID" 2>/dev/null; then
        echo "ERROR: eugraph-server died during startup" >&2
        cat "$LOG_FILE" >&2
        exit 1
    fi
    if python3 - "$WEB_PORT" <<'PY'
import sys
import time
import urllib.request

port = sys.argv[1]
try:
    with urllib.request.urlopen(f"http://127.0.0.1:{port}/healthz", timeout=1) as response:
        if response.status == 200 and response.read() == b"ok\n":
            raise SystemExit(0)
except Exception:
    pass
raise SystemExit(1)
PY
    then
        ready=1
        break
    fi
    sleep 1
done

if [[ "$ready" -ne 1 ]]; then
    echo "ERROR: web console did not become ready on 127.0.0.1:${WEB_PORT}" >&2
    cat "$LOG_FILE" >&2
    exit 1
fi

export WEB_PORT BOLT_PORT THRIFT_PORT
# Used by the port-conflict regression test.
export EUGRAPH_SERVER_BINARY="$SERVER"
"$PYTEST" -q "$TEST_SCRIPT"
