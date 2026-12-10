#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
SERVER="${1:-${ROOT}/build/cache_server}"
HOST="127.0.0.1"

if ! command -v lsof >/dev/null 2>&1; then
  echo "missing lsof; install it to locate the test server's listening port" >&2
  exit 2
fi

"${SERVER}" 0 &
SERVER_PID=$!

cleanup() {
  kill "${SERVER_PID}" 2>/dev/null || true
  wait "${SERVER_PID}" 2>/dev/null || true
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

# Ask only for the socket owned by this process so parallel runs use separate ports.
for ((attempt=0; attempt<50; attempt++)); do
  if ! kill -0 "${SERVER_PID}" 2>/dev/null; then
    echo "cache_server exited before opening a listening port" >&2
    exit 1
  fi
  if PORT="$(lsof -nP -a -p "${SERVER_PID}" -iTCP@"${HOST}" -sTCP:LISTEN -Fn |
              sed -n 's/^n.*://p')" && [[ -n "${PORT}" ]]; then
    bash "${ROOT}/tests/redis/run_unit_tests.sh" "${HOST}" "${PORT}"
    exit 0
  fi
  sleep 0.1
done

echo "timed out waiting for cache_server to open a listening port" >&2
exit 1
