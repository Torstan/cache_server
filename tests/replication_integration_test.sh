#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SERVER="${1:-${ROOT}/build/cache_server}"
HOST="127.0.0.1"

MASTER_BIND_PORT="${CACHE_SERVER_MASTER_PORT:-0}"
REPLICA_A_BIND_PORT="${CACHE_SERVER_REPLICA_A_PORT:-0}"
REPLICA_B_BIND_PORT="${CACHE_SERVER_REPLICA_B_PORT:-0}"
MASTER_PORT=""
REPLICA_A_PORT=""
REPLICA_B_PORT=""

if [[ "${MASTER_BIND_PORT}" == "0" || "${REPLICA_A_BIND_PORT}" == "0" || "${REPLICA_B_BIND_PORT}" == "0" ]]; then
  if ! command -v lsof >/dev/null 2>&1; then
    echo "missing lsof; install it or set CACHE_SERVER_MASTER_PORT / CACHE_SERVER_REPLICA_A_PORT / CACHE_SERVER_REPLICA_B_PORT" >&2
    exit 2
  fi
fi

RESP_COMMAND="${ROOT}/tests/redis/harness/resp_command.tcl"
TCLSH="${TCLSH:-}"
if [[ -z "${TCLSH}" ]]; then
  TCLSH="$(command -v tclsh || true)"
fi

if [[ ! -x "${SERVER}" ]]; then
  echo "missing ${SERVER}; build cache_server first" >&2
  exit 2
fi
if [[ -z "${TCLSH}" || ! -x "${TCLSH}" ]]; then
  echo "missing tclsh; install Tcl" >&2
  exit 2
fi
if [[ ! -f "${RESP_COMMAND}" ]]; then
  echo "missing ${RESP_COMMAND}" >&2
  exit 2
fi

LOG_DIR="$(mktemp -d -t cache-server-repl-test-XXXXXX)"
MASTER_LOG="${LOG_DIR}/master.log"
REPLICA_A_LOG="${LOG_DIR}/replica_a.log"
REPLICA_B_LOG="${LOG_DIR}/replica_b.log"

MASTER_PID=""
REPLICA_A_PID=""
REPLICA_B_PID=""

cleanup() {
  for pid in "${MASTER_PID}" "${REPLICA_A_PID}" "${REPLICA_B_PID}"; do
    if [[ -n "${pid}" ]]; then
      kill "${pid}" 2>/dev/null || true
    fi
  done
  for pid in "${MASTER_PID}" "${REPLICA_A_PID}" "${REPLICA_B_PID}"; do
    if [[ -n "${pid}" ]]; then
      wait "${pid}" 2>/dev/null || true
    fi
  done
  if [[ -n "${KEEP_LOGS:-}" ]]; then
    echo "logs preserved at ${LOG_DIR}" >&2
  else
    rm -rf "${LOG_DIR}"
  fi
}
trap cleanup EXIT

wait_for_port() {
  local port="$1"
  local label="$2"
  for _ in $(seq 1 100); do
    if (exec 3<>"/dev/tcp/${HOST}/${port}") 2>/dev/null; then
      exec 3<&-
      exec 3>&-
      return 0
    fi
    sleep 0.05
  done
  echo "timed out waiting for ${label} on port ${port}" >&2
  return 1
}

wait_for_listening_port() {
  local pid="$1"
  local bind_port="$2"
  local label="$3"
  if [[ "${bind_port}" != "0" ]]; then
    wait_for_port "${bind_port}" "${label}"
    printf '%s\n' "${bind_port}"
    return 0
  fi
  for _ in $(seq 1 100); do
    if ! kill -0 "${pid}" 2>/dev/null; then
      echo "${label} exited before opening a listening port" >&2
      return 1
    fi
    local found=""
    found="$(lsof -nP -a -p "${pid}" -iTCP@"${HOST}" -sTCP:LISTEN -Fn 2>/dev/null | sed -n 's/^n.*://p' | head -n 1 || true)"
    if [[ -n "${found}" ]]; then
      printf '%s\n' "${found}"
      return 0
    fi
    sleep 0.05
  done
  echo "timed out waiting for ${label} to open a listening port" >&2
  return 1
}

expect() {
  local label="$1"
  local expected="$2"
  local actual="$3"
  if [[ "${actual}" != "${expected}" ]]; then
    echo "FAIL [${label}]: expected '${expected}', got '${actual}'" >&2
    exit 1
  fi
}

expect_int_in_range() {
  local label="$1"
  local lo="$2"
  local hi="$3"
  local actual="$4"
  if ! [[ "${actual}" =~ ^-?[0-9]+$ ]]; then
    echo "FAIL [${label}]: expected integer in [${lo},${hi}], got '${actual}'" >&2
    exit 1
  fi
  if (( actual < lo || actual > hi )); then
    echo "FAIL [${label}]: expected integer in [${lo},${hi}], got ${actual}" >&2
    exit 1
  fi
}

expect_contains() {
  local label="$1"
  local needle="$2"
  local actual="$3"
  if [[ "${actual}" != *"${needle}"* ]]; then
    echo "FAIL [${label}]: expected output to contain '${needle}', got '${actual}'" >&2
    exit 1
  fi
}

redis_command() {
  local port="$1"
  shift
  "${TCLSH}" "${RESP_COMMAND}" "${HOST}" "${port}" "$@"
}

cli_master() { redis_command "${MASTER_PORT}" "$@"; }
cli_replica_a() { redis_command "${REPLICA_A_PORT}" "$@"; }
cli_replica_b() { redis_command "${REPLICA_B_PORT}" "$@"; }

# Launch master
"${SERVER}" "${MASTER_BIND_PORT}" 1 64 >"${MASTER_LOG}" 2>&1 &
MASTER_PID=$!

MASTER_PORT="$(wait_for_listening_port "${MASTER_PID}" "${MASTER_BIND_PORT}" "master")"

# A failed listener must stop its maintenance thread before freeing the engine.
for _ in $(seq 1 5); do
  startup_status=0
  "${SERVER}" "${MASTER_PORT}" 1 64 >"${LOG_DIR}/occupied-port.log" 2>&1 || startup_status=$?
  expect "occupied-port startup exits cleanly" "1" "${startup_status}"
done

# Launch replicas (with --replica-reads to allow GET-style verification)
"${SERVER}" "${REPLICA_A_BIND_PORT}" 1 64 \
  --replica \
  "--master=${HOST}:${MASTER_PORT}" \
  --replica-id=replica-a \
  --replica-reads \
  >"${REPLICA_A_LOG}" 2>&1 &
REPLICA_A_PID=$!

"${SERVER}" "${REPLICA_B_BIND_PORT}" 1 64 \
  --replica \
  "--master=${HOST}:${MASTER_PORT}" \
  --replica-id=replica-b \
  --replica-reads \
  >"${REPLICA_B_LOG}" 2>&1 &
REPLICA_B_PID=$!

REPLICA_A_PORT="$(wait_for_listening_port "${REPLICA_A_PID}" "${REPLICA_A_BIND_PORT}" "replica-a")"
REPLICA_B_PORT="$(wait_for_listening_port "${REPLICA_B_PID}" "${REPLICA_B_BIND_PORT}" "replica-b")"

# Issue ~25 writes against the master.
expect "master SET k1"   "OK" "$(cli_master SET k1 v1)"
expect "master SET k2"   "OK" "$(cli_master SET k2 v2)"
expect "master DEL k2"   "1"  "$(cli_master DEL k2)"
expect "master SET k3"   "OK" "$(cli_master SET k3 hello)"
expect "master APPEND k3" "11" "$(cli_master APPEND k3 ' world')"
expect "master SET k4"   "OK" "$(cli_master SET k4 100)"
expect "master INCR k4"  "101" "$(cli_master INCR k4)"
expect "master INCRBY k4" "111" "$(cli_master INCRBY k4 10)"

expect "master HSET h1 a"     "1" "$(cli_master HSET h1 a 1)"
expect "master HSET h1 b"     "1" "$(cli_master HSET h1 b 2)"
expect "master HSET h1 c"     "1" "$(cli_master HSET h1 c 3)"
expect "master HDEL h1 b"     "1" "$(cli_master HDEL h1 b)"

expect "master SADD s1 m1"    "1" "$(cli_master SADD s1 m1)"
expect "master SADD s1 m2"    "1" "$(cli_master SADD s1 m2)"
expect "master SADD s1 m3"    "1" "$(cli_master SADD s1 m3)"
expect "master SREM s1 m3"    "1" "$(cli_master SREM s1 m3)"

expect "master ZADD z1 m1"    "1" "$(cli_master ZADD z1 1.5 m1)"
expect "master ZADD z1 m2"    "1" "$(cli_master ZADD z1 2 m2)"
expect "master ZADD z1 m3"    "1" "$(cli_master ZADD z1 3 m3)"
expect "master ZREM z1 m3"    "1" "$(cli_master ZREM z1 m3)"

expect "master SET ttlkey"    "OK" "$(cli_master SET ttlkey v EX 100)"
expect "master EXPIRE k1"     "1"  "$(cli_master EXPIRE k1 200)"

expect "master SET disposable" "OK" "$(cli_master SET disposable bye)"
expect "master DEL disposable" "1"  "$(cli_master DEL disposable)"

# Wait for asynchronous replication (link reconnects every ~1s). Replication is
# asynchronous per slot, so poll terminal states across all mutated slots rather
# than only k4/disposable (a poll midway through writes can observe k4=111 and
# disposable=0 before later slots such as z1/ttlkey have been written).
wait_for_convergence() {
  local port="$1"
  local label="$2"
  local deadline=$(( SECONDS + 30 ))
  local got_k3="" got_k4="" got_ttl_k1="" got_h1_c="" got_h1_b=""
  local got_s1_m2="" got_s1_m3="" got_z1_m2="" got_z1_m3=""
  local got_ttlkey="" got_disposable=""
  while (( SECONDS < deadline )); do
    got_k3="$(redis_command "${port}" GET k3 2>&1 || true)"
    got_k4="$(redis_command "${port}" GET k4 2>&1 || true)"
    got_ttl_k1="$(redis_command "${port}" TTL k1 2>&1 || true)"
    got_h1_c="$(redis_command "${port}" HGET h1 c 2>&1 || true)"
    got_h1_b="$(redis_command "${port}" HEXISTS h1 b 2>&1 || true)"
    got_s1_m2="$(redis_command "${port}" SISMEMBER s1 m2 2>&1 || true)"
    got_s1_m3="$(redis_command "${port}" SISMEMBER s1 m3 2>&1 || true)"
    got_z1_m2="$(redis_command "${port}" ZSCORE z1 m2 2>&1 || true)"
    got_z1_m3="$(redis_command "${port}" ZSCORE z1 m3 2>&1 || true)"
    got_ttlkey="$(redis_command "${port}" GET ttlkey 2>&1 || true)"
    got_disposable="$(redis_command "${port}" EXISTS disposable 2>&1 || true)"
    if [[ "${got_k3}" == "hello world" && "${got_k4}" == "111" &&
          "${got_ttl_k1}" =~ ^[0-9]+$ && "${got_ttl_k1}" -gt 0 &&
          "${got_h1_c}" == "3" && "${got_h1_b}" == "0" &&
          "${got_s1_m2}" == "1" && "${got_s1_m3}" == "0" &&
          "${got_z1_m2}" == "2" && -z "${got_z1_m3}" &&
          "${got_ttlkey}" == "v" && "${got_disposable}" == "0" ]]; then
      return 0
    fi
    sleep 0.2
  done
  echo "FAIL [${label}]: timed out waiting for replica convergence (k3='${got_k3}', k4='${got_k4}', ttl_k1='${got_ttl_k1}', h1_c='${got_h1_c}', s1_m2='${got_s1_m2}', z1_m2='${got_z1_m2}', ttlkey='${got_ttlkey}', disposable='${got_disposable}')" >&2
  exit 1
}

wait_for_convergence "${REPLICA_A_PORT}" "replica-a"
wait_for_convergence "${REPLICA_B_PORT}" "replica-b"

verify_replica() {
  local port="$1"
  local label="$2"

  expect "${label} GET k1"        "v1"          "$(redis_command "${port}" GET k1)"
  expect "${label} EXISTS k2"     "0"           "$(redis_command "${port}" EXISTS k2)"
  expect "${label} GET k3"        "hello world" "$(redis_command "${port}" GET k3)"
  expect "${label} GET k4"        "111"         "$(redis_command "${port}" GET k4)"
  expect "${label} MGET across slots" "v1 111" "$(redis_command "${port}" MGET k1 k4)"
  expect "${label} EXISTS across slots" "2" "$(redis_command "${port}" EXISTS k1 k4 missing)"
  expect_contains "${label} SCAN" "k1" "$(redis_command "${port}" SCAN 0 COUNT 1000000)"

  expect "${label} HGET h1 a"     "1"           "$(redis_command "${port}" HGET h1 a)"
  expect "${label} HGET h1 c"     "3"           "$(redis_command "${port}" HGET h1 c)"
  expect "${label} HEXISTS h1 b"  "0"           "$(redis_command "${port}" HEXISTS h1 b)"

  expect "${label} SISMEMBER s1 m1" "1" "$(redis_command "${port}" SISMEMBER s1 m1)"
  expect "${label} SISMEMBER s1 m2" "1" "$(redis_command "${port}" SISMEMBER s1 m2)"
  expect "${label} SISMEMBER s1 m3" "0" "$(redis_command "${port}" SISMEMBER s1 m3)"

  expect "${label} ZSCORE z1 m1"  "1.5" "$(redis_command "${port}" ZSCORE z1 m1)"
  expect "${label} ZSCORE z1 m2"  "2"   "$(redis_command "${port}" ZSCORE z1 m2)"
  local z1_m3_score
  z1_m3_score="$(redis_command "${port}" ZSCORE z1 m3)"
  expect "${label} ZSCORE z1 m3 (deleted)" "" "${z1_m3_score}"

  local ttl_v
  ttl_v="$(redis_command "${port}" TTL ttlkey)"
  expect_int_in_range "${label} TTL ttlkey" 1 100 "${ttl_v}"

  local ttl_k1
  ttl_k1="$(redis_command "${port}" TTL k1)"
  expect_int_in_range "${label} TTL k1" 1 200 "${ttl_k1}"

  expect "${label} EXISTS disposable" "0" "$(redis_command "${port}" EXISTS disposable)"
}

verify_replica "${REPLICA_A_PORT}" "replica-a"
verify_replica "${REPLICA_B_PORT}" "replica-b"

# Replicas must reject writes with READONLY.
readonly_out_a="$(cli_replica_a SET should_fail x 2>&1 || true)"
expect_contains "replica-a write rejection" "READONLY" "${readonly_out_a}"
readonly_out_b="$(cli_replica_b SET should_fail x 2>&1 || true)"
expect_contains "replica-b write rejection" "READONLY" "${readonly_out_b}"

# Default replica policy must reject reads at the actual network entry point.
kill "${REPLICA_B_PID}"
wait "${REPLICA_B_PID}" 2>/dev/null || true
REPLICA_B_PID=""
"${SERVER}" "${REPLICA_B_BIND_PORT}" 1 64 \
  --replica "--master=${HOST}:${MASTER_PORT}" --replica-id=replica-b \
  >>"${REPLICA_B_LOG}" 2>&1 &
REPLICA_B_PID=$!
REPLICA_B_PORT="$(wait_for_listening_port "${REPLICA_B_PID}" "${REPLICA_B_BIND_PORT}" "replica-b without reads")"
expect_contains "replica-b reads disabled" "replica reads are disabled" \
  "$(cli_replica_b GET k1 2>&1 || true)"

for pid in "${MASTER_PID}" "${REPLICA_A_PID}" "${REPLICA_B_PID}"; do
  if [[ -n "${pid}" ]]; then
    kill "${pid}" 2>/dev/null || true
  fi
done
for pid in "${MASTER_PID}" "${REPLICA_A_PID}" "${REPLICA_B_PID}"; do
  if [[ -n "${pid}" ]]; then
    wait "${pid}" 2>/dev/null || true
  fi
done
MASTER_PID=""
REPLICA_A_PID=""
REPLICA_B_PID=""

SANITIZER_RE="ERROR: AddressSanitizer|ERROR: LeakSanitizer|WARNING: ThreadSanitizer|SUMMARY: UndefinedBehaviorSanitizer|runtime error:"
if grep -E -q "${SANITIZER_RE}" "${MASTER_LOG}" "${REPLICA_A_LOG}" "${REPLICA_B_LOG}" 2>/dev/null; then
  echo "FAIL [sanitizer]: detected sanitizer report in server logs" >&2
  grep -E -n -C 3 "${SANITIZER_RE}" "${MASTER_LOG}" "${REPLICA_A_LOG}" "${REPLICA_B_LOG}" >&2 || true
  exit 1
fi

echo "replication integration test PASSED"
