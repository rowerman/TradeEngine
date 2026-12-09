#!/usr/bin/env bash

set -euo pipefail

SCRIPT_DIR=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
ROOT_DIR=$(cd -- "$SCRIPT_DIR/../.." && pwd)
TREE_ROOT=$(cd -- "$ROOT_DIR/../.." && pwd)

OMSLEDGER_BUILD_DIR=${OMSLEDGER_BUILD_DIR:-"$ROOT_DIR/build"}
RAFTKV_ROOT=${RAFTKV_ROOT:-"$TREE_ROOT/Raft/RaftKV"}
RAFTPD_ROOT=${RAFTPD_ROOT:-"$TREE_ROOT/Raft/RaftPD"}
KV_BUILD_DIR=${KV_BUILD_DIR:-"$RAFTKV_ROOT/build"}
PD_BUILD_DIR=${PD_BUILD_DIR:-"$RAFTPD_ROOT/build"}
TEST_BIN=${TEST_BIN:-"$OMSLEDGER_BUILD_DIR/tests/settlement_engine_integration_test"}
KV_SERVER_BIN=${KV_SERVER_BIN:-"$KV_BUILD_DIR/raftkv_server"}
KV_CLI_BIN=${KV_CLI_BIN:-"$KV_BUILD_DIR/raftkv_cli"}
PD_SERVER_BIN=${PD_SERVER_BIN:-"$PD_BUILD_DIR/raftpd_server"}
AGENT_BIN=${AGENT_BIN:-"$PD_BUILD_DIR/pd_kv_agent"}

PD_PORT_BASE=${PD_PORT_BASE:-19101}
KV_PORT_BASE=${KV_PORT_BASE:-20101}
WAIT_TIMEOUT_SECONDS=${WAIT_TIMEOUT_SECONDS:-600}
TEST_TIMEOUT_SECONDS=${TEST_TIMEOUT_SECONDS:-600}

for binary in \
  "$TEST_BIN" "$KV_SERVER_BIN" "$KV_CLI_BIN" \
  "$PD_SERVER_BIN" "$AGENT_BIN"; do
  if [[ ! -x "$binary" ]]; then
    echo "settlement integration binary is not executable: $binary" >&2
    exit 2
  fi
done

RUN_DIR=$(mktemp -d "$OMSLEDGER_BUILD_DIR/settlement-integration.XXXXXX")
PD_DATA_DIR="$RUN_DIR/pd-data"
KV_DATA_DIR="$RUN_DIR/kv-data"
LOG_DIR="$RUN_DIR/logs"
WORK_DIR="$RUN_DIR/work"
PID_DIR="$RUN_DIR/pids"
mkdir -p "$PD_DATA_DIR" "$KV_DATA_DIR" \
  "$LOG_DIR" "$WORK_DIR" "$PID_DIR"

declare -A PD_PIDS=()
declare -A KV_PIDS=()
AGENT_PID=""
TEST_PID=""
CLEANED=0

pd_port() {
  echo $((PD_PORT_BASE + $1 - 1))
}

kv_port() {
  echo $((KV_PORT_BASE + $1 - 1))
}

pd_endpoint() {
  echo "127.0.0.1:$(pd_port "$1")"
}

kv_endpoint() {
  echo "127.0.0.1:$(kv_port "$1")"
}

port_is_used() {
  (echo >"/dev/tcp/127.0.0.1/$1") >/dev/null 2>&1
}

owned_process() {
  local pid=$1
  local marker=$2
  [[ -n "$pid" && -r "/proc/$pid/cmdline" ]] || return 1
  tr '\0' '\n' <"/proc/$pid/cmdline" |
    grep -Fq -- "$marker"
}

stop_pid() {
  local pid=$1
  local marker=$2
  if owned_process "$pid" "$marker"; then
    kill -TERM "$pid" 2>/dev/null || true
  fi
}

cleanup() {
  if (( CLEANED )); then
    return
  fi
  CLEANED=1
  stop_pid "$TEST_PID" "$TEST_BIN"
  stop_pid "$AGENT_PID" "$AGENT_BIN"
  local node_id
  for node_id in 1 2 3; do
    stop_pid "${KV_PIDS[$node_id]:-}" \
      "--data-dir=$KV_DATA_DIR/node$node_id"
  done
  for node_id in 1 2 3; do
    stop_pid "${PD_PIDS[$node_id]:-}" \
      "--data-dir=$PD_DATA_DIR/node$node_id"
  done
}
trap cleanup EXIT INT TERM

for node_id in 1 2 3; do
  if port_is_used "$(pd_port "$node_id")"; then
    echo "PD port $(pd_port "$node_id") is already in use" >&2
    exit 2
  fi
  if port_is_used "$(kv_port "$node_id")"; then
    echo "KV port $(kv_port "$node_id") is already in use" >&2
    exit 2
  fi
done

PD_PEERS=""
PD_ENDPOINTS=""
KV_PEERS=""
for node_id in 1 2 3; do
  [[ -z "$PD_PEERS" ]] || PD_PEERS+=","
  PD_PEERS+="$node_id@$(pd_endpoint "$node_id")"
  [[ -z "$PD_ENDPOINTS" ]] || PD_ENDPOINTS+=","
  PD_ENDPOINTS+="$(pd_endpoint "$node_id")"
  [[ -z "$KV_PEERS" ]] || KV_PEERS+=","
  KV_PEERS+="$node_id@$(kv_endpoint "$node_id")"
done

start_pd() {
  local node_id=$1
  local data_dir="$PD_DATA_DIR/node$node_id"
  mkdir -p "$data_dir"
  "$PD_SERVER_BIN" \
    --node-id="$node_id" \
    --listen="$(pd_endpoint "$node_id")" \
    --peers="$PD_PEERS" \
    --data-dir="$data_dir" \
    --max-replicas=3 \
    --schedule-interval-ms=100 \
    --store-heartbeat-timeout-ms=1500 \
    --max-pending-operators=64 \
    --tso-lease-window-ms=3000 \
    --balance-tolerance=1 \
    --max-region-size-bytes=1073741824 \
    --max-region-write-qps=0 \
    >"$LOG_DIR/pd-$node_id.log" 2>&1 &
  PD_PIDS[$node_id]=$!
  echo "${PD_PIDS[$node_id]}" >"$PID_DIR/pd-$node_id.pid"
}

start_kv() {
  local node_id=$1
  local data_dir="$KV_DATA_DIR/node$node_id"
  mkdir -p "$data_dir"
  "$KV_SERVER_BIN" \
    --id="$node_id" \
    --addr="$(kv_endpoint "$node_id")" \
    --listen-ip=127.0.0.1 \
    --peers="$KV_PEERS" \
    --voters=1,2,3 \
    --data-dir="$data_dir" \
    --rpc-io-threads=2 \
    >"$LOG_DIR/kv-$node_id.log" 2>&1 &
  KV_PIDS[$node_id]=$!
  echo "${KV_PIDS[$node_id]}" >"$PID_DIR/kv-$node_id.pid"
}

find_kv_leaders() {
  local output_file=$1
  : >"$output_file"
  local node_id
  for node_id in 1 2 3; do
    [[ -n "${KV_PIDS[$node_id]:-}" ]] || continue
    local node_output="$WORK_DIR/kv-$node_id.leader"
    printf 'status\n' >"$WORK_DIR/status.cmd"
    if "$KV_CLI_BIN" \
      --endpoints="$(kv_endpoint "$node_id")" \
      --commands="$WORK_DIR/status.cmd" \
      --timeout-ms=500 \
      --max-retries=1 >"$node_output" 2>&1 &&
      grep -Fq "role=leader" "$node_output"; then
      echo "$node_id" >>"$output_file"
    fi
  done
}

wait_for_kv_cluster() {
  local deadline=$((SECONDS + WAIT_TIMEOUT_SECONDS))
  while (( SECONDS < deadline )); do
    find_kv_leaders "$WORK_DIR/leaders"
    if [[ "$(wc -l <"$WORK_DIR/leaders")" == "1" ]]; then
      return 0
    fi
    sleep 0.2
  done
  return 1
}

wait_for_new_kv_leader() {
  local old_leader=$1
  local deadline=$((SECONDS + WAIT_TIMEOUT_SECONDS))
  while (( SECONDS < deadline )); do
    find_kv_leaders "$WORK_DIR/leaders"
    if [[ "$(wc -l <"$WORK_DIR/leaders")" == "1" ]]; then
      local new_leader
      new_leader=$(head -n 1 "$WORK_DIR/leaders")
      if [[ "$new_leader" != "$old_leader" ]]; then
        echo "$new_leader"
        return 0
      fi
    fi
    sleep 0.2
  done
  return 1
}

wait_for_stable_kv_leader() {
  local stable_checks=0
  local candidate=""
  local deadline=$((SECONDS + WAIT_TIMEOUT_SECONDS))
  while (( SECONDS < deadline )); do
    find_kv_leaders "$WORK_DIR/leaders"
    if [[ "$(wc -l <"$WORK_DIR/leaders")" == "1" ]]; then
      local current
      current=$(head -n 1 "$WORK_DIR/leaders")
      if [[ "$current" == "$candidate" ]]; then
        stable_checks=$((stable_checks + 1))
      else
        candidate=$current
        stable_checks=1
      fi
      if (( stable_checks >= 5 )); then
        echo "$candidate"
        return 0
      fi
    else
      candidate=""
      stable_checks=0
    fi
    sleep 0.2
  done
  return 1
}

wait_for_file() {
  local path=$1
  local deadline=$((SECONDS + WAIT_TIMEOUT_SECONDS))
  while (( SECONDS < deadline )); do
    if [[ -f "$path" ]]; then
      return 0
    fi
    sleep 0.1
  done
  return 1
}

for node_id in 1 2 3; do
  start_pd "$node_id"
done
for node_id in 1 2 3; do
  start_kv "$node_id"
done
wait_for_kv_cluster || {
  echo "RaftKV cluster did not become ready" >&2
  exit 1
}

"$AGENT_BIN" \
  --pd-endpoints="$PD_ENDPOINTS" \
  --kv-nodes="1@$(kv_endpoint 1),2@$(kv_endpoint 2),3@$(kv_endpoint 3)" \
  --region-id=1 \
  --interval-ms=200 \
  --timeout-ms=1000 \
  --capacity-bytes=1073741824 \
  >"$LOG_DIR/agent.log" 2>&1 &
AGENT_PID=$!
echo "$AGENT_PID" >"$PID_DIR/agent.pid"
sleep 0.5

READY_MARKER="$WORK_DIR/fault-ready"
DONE_MARKER="$WORK_DIR/fault-done"
"$TEST_BIN" \
  --pd-endpoint="$(pd_endpoint 1)" \
  --fault-ready="$READY_MARKER" \
  --fault-done="$DONE_MARKER" \
  --timeout-seconds="$TEST_TIMEOUT_SECONDS" \
  >"$LOG_DIR/settlement-integration.log" 2>&1 &
TEST_PID=$!
echo "$TEST_PID" >"$PID_DIR/settlement-integration.pid"

wait_for_file "$READY_MARKER" || {
  echo "settlement workload did not reach fault barrier" >&2
  cat "$LOG_DIR/settlement-integration.log" >&2
  exit 1
}

FAILED_LEADER=$(wait_for_stable_kv_leader) || {
  echo "could not identify stable RaftKV leader" >&2
  exit 1
}
FAILED_PID=${KV_PIDS[$FAILED_LEADER]:-}
kill -9 "$FAILED_PID"
wait "$FAILED_PID" 2>/dev/null || true
KV_PIDS[$FAILED_LEADER]=""

NEW_LEADER=$(wait_for_new_kv_leader "$FAILED_LEADER") || {
  echo "RaftKV did not elect a new leader" >&2
  exit 1
}
touch "$DONE_MARKER"

if wait "$TEST_PID"; then
  TEST_PID=""
else
  cat "$LOG_DIR/settlement-integration.log" >&2
  exit 1
fi

echo "settlement cluster integration passed: leader $FAILED_LEADER -> $NEW_LEADER"
