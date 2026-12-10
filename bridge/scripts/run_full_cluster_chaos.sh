#!/usr/bin/env bash

set -euo pipefail

SCRIPT_DIR=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
ROOT_DIR=$(cd -- "$SCRIPT_DIR/.." && pwd)
RAFT_ROOT=${RAFT_ROOT:-"$ROOT_DIR/../../Raft"}
RAFTKV_ROOT=${RAFTKV_ROOT:-"$RAFT_ROOT/RaftKV"}
RAFTPD_ROOT=${RAFTPD_ROOT:-"$RAFT_ROOT/RaftPD"}
RAFTPROXY_ROOT=${RAFTPROXY_ROOT:-"$RAFT_ROOT/RaftProxy"}

BRIDGE_BUILD_DIR=${BRIDGE_BUILD_DIR:-"$ROOT_DIR/build"}
KV_BUILD_DIR=${KV_BUILD_DIR:-"$RAFTKV_ROOT/build"}
PD_BUILD_DIR=${PD_BUILD_DIR:-"$RAFTPD_ROOT/build"}
PROXY_BUILD_DIR=${PROXY_BUILD_DIR:-"$RAFTPROXY_ROOT/build"}
KV_CONFIG=${KV_CONFIG:-"$ROOT_DIR/scripts/chaos-raftkv.conf"}

PD_PORT_BASE=${PD_PORT_BASE:-33001}
KV_PORT_BASE=${KV_PORT_BASE:-34001}
PROXY_PORT=${PROXY_PORT:-36379}
ROUNDS=${ROUNDS:-3}
ORDERS=${ORDERS:-100000}
STAGE1_END=${STAGE1_END:-70000}
LEADER_FAULT_ORDER=${LEADER_FAULT_ORDER:-50000}
SNAPSHOT_INTERVAL=${SNAPSHOT_INTERVAL:-1024}
RESULT_FILE=${RESULT_FILE:-"$ROOT_DIR/results/20261210-7-cluster.json"}
WAIT_TIMEOUT_SECONDS=${WAIT_TIMEOUT_SECONDS:-600}
AUTO_BUILD=${AUTO_BUILD:-1}
DATABASE=${DATABASE:-"/home/hanwen/quant/data/databases/quant.duckdb"}
START_DATE=${START_DATE:-"2026-09-21"}
END_DATE=${END_DATE:-"2026-09-30"}
STOCK_CODE=${STOCK_CODE:-"SH600000"}
SYMBOL_ID=${SYMBOL_ID:-7}

KV_SERVER_BIN=${KV_SERVER_BIN:-"$KV_BUILD_DIR/raftkv_server"}
KV_CLI_BIN=${KV_CLI_BIN:-"$KV_BUILD_DIR/raftkv_cli"}
PD_SERVER_BIN=${PD_SERVER_BIN:-"$PD_BUILD_DIR/raftpd_server"}
AGENT_BIN=${AGENT_BIN:-"$PD_BUILD_DIR/pd_kv_agent"}
PROXY_BIN=${PROXY_BIN:-"$PROXY_BUILD_DIR/raftproxy"}
BRIDGE_BIN=${BRIDGE_BIN:-"$BRIDGE_BUILD_DIR/tradebridge_cluster"}

while (($# > 0)); do
  case "$1" in
    --rounds)
      ROUNDS=$2
      shift 2
      ;;
    --orders)
      ORDERS=$2
      shift 2
      ;;
    --stage1-end)
      STAGE1_END=$2
      shift 2
      ;;
    --leader-fault-order)
      LEADER_FAULT_ORDER=$2
      shift 2
      ;;
    --snapshot-interval)
      SNAPSHOT_INTERVAL=$2
      shift 2
      ;;
    --result)
      RESULT_FILE=$2
      shift 2
      ;;
    --run-dir)
      CHAOS_RUN_DIR=$2
      shift 2
      ;;
    --no-build)
      AUTO_BUILD=0
      shift
      ;;
    --help|-h)
      sed -n '3,145p' "$0"
      exit 0
      ;;
    *)
      echo "unknown argument: $1" >&2
      exit 2
      ;;
  esac
done

if (( ROUNDS < 1 || ORDERS < 4 || ORDERS % 2 != 0 ||
      STAGE1_END <= 0 || STAGE1_END % 2 != 0 ||
      STAGE1_END >= ORDERS || LEADER_FAULT_ORDER <= 0 ||
      LEADER_FAULT_ORDER % 2 != 0 ||
      LEADER_FAULT_ORDER >= STAGE1_END ||
      SNAPSHOT_INTERVAL <= 0 )); then
  echo "invalid chaos workload parameters" >&2
  exit 2
fi

timestamp() {
  date -u +"%Y-%m-%dT%H:%M:%SZ"
}

log() {
  echo "[$(timestamp)] $*"
}

die() {
  echo "[$(timestamp)] ERROR: $*" >&2
  if [[ -n "${ROUND_DIR:-}" ]]; then
    echo "round directory: $ROUND_DIR" >&2
  fi
  exit 1
}

port_is_used() {
  local port=$1
  (echo >"/dev/tcp/127.0.0.1/$port") >/dev/null 2>&1
}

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
  owned_process "$pid" "$marker" || return 0
  kill -TERM "$pid" 2>/dev/null || true
  local attempt
  for attempt in $(seq 1 50); do
    kill -0 "$pid" 2>/dev/null || break
    sleep 0.1
  done
  if kill -0 "$pid" 2>/dev/null; then
    kill -9 "$pid" 2>/dev/null || true
  fi
  wait "$pid" 2>/dev/null || true
}

if [[ "$AUTO_BUILD" == "1" ]]; then
  if [[ ! -f "$KV_BUILD_DIR/CMakeCache.txt" ]]; then
    cmake -S "$RAFTKV_ROOT" -B "$KV_BUILD_DIR" -G Ninja
  fi
  if [[ ! -f "$PD_BUILD_DIR/CMakeCache.txt" ]]; then
    cmake -S "$RAFTPD_ROOT" -B "$PD_BUILD_DIR" -G Ninja
  fi
  if [[ ! -f "$PROXY_BUILD_DIR/CMakeCache.txt" ]]; then
    cmake -S "$RAFTPROXY_ROOT" -B "$PROXY_BUILD_DIR" -G Ninja
  fi
  if [[ ! -f "$BRIDGE_BUILD_DIR/CMakeCache.txt" ]]; then
    cmake -S "$ROOT_DIR" -B "$BRIDGE_BUILD_DIR" -G Ninja
  fi
  cmake --build "$KV_BUILD_DIR" --target raftkv_server raftkv_cli
  cmake --build "$PD_BUILD_DIR" --target raftpd_server pd_kv_agent
  cmake --build "$PROXY_BUILD_DIR" --target raftproxy
  cmake --build "$BRIDGE_BUILD_DIR" --target tradebridge_cluster
fi

for binary in \
  "$KV_SERVER_BIN" "$KV_CLI_BIN" "$PD_SERVER_BIN" "$AGENT_BIN" \
  "$PROXY_BIN" "$BRIDGE_BIN"; do
  [[ -x "$binary" ]] || die "binary is not executable: $binary"
done
command -v redis-cli >/dev/null 2>&1 ||
  die "redis-cli is required"
[[ -f "$DATABASE" ]] || die "DuckDB database not found: $DATABASE"
[[ -f "$KV_CONFIG" ]] || die "RaftKV config not found: $KV_CONFIG"

if [[ -n "${CHAOS_RUN_DIR:-}" ]]; then
  [[ ! -e "$CHAOS_RUN_DIR" || -z "$(find "$CHAOS_RUN_DIR" \
    -mindepth 1 -maxdepth 1 -print -quit 2>/dev/null)" ]] ||
    die "CHAOS_RUN_DIR must be empty: $CHAOS_RUN_DIR"
  mkdir -p "$CHAOS_RUN_DIR"
else
  mkdir -p "$ROOT_DIR/results"
  CHAOS_RUN_DIR=$(mktemp -d \
    "$ROOT_DIR/results/full-cluster-chaos.XXXXXX")
fi

PD_PIDS=()
KV_PIDS=()
AGENT_PID=""
PROXY_PID=""
STAGE1_PID=""
STAGE2_PID=""
CLEANED=0

cleanup_round() {
  if (( CLEANED )); then
    return
  fi
  CLEANED=1
  stop_pid "$STAGE2_PID" "$BRIDGE_BIN"
  stop_pid "$STAGE1_PID" "$BRIDGE_BIN"
  stop_pid "$PROXY_PID" "$PROXY_BIN"
  stop_pid "$AGENT_PID" "$AGENT_BIN"
  local node
  for node in 1 2 3; do
    stop_pid "${KV_PIDS[$node]:-}" \
      "--data-dir=$KV_DATA_DIR/node$node"
  done
  for node in 1 2 3; do
    stop_pid "${PD_PIDS[$node]:-}" \
      "--data-dir=$PD_DATA_DIR/node$node"
  done
}
trap cleanup_round EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

wait_for_kv_cluster() {
  printf 'status\n' >"$WORK_DIR/status.cmd"
  local deadline=$((SECONDS + WAIT_TIMEOUT_SECONDS))
  while (( SECONDS < deadline )); do
    local leaders=0
    local node
    for node in 1 2 3; do
      local output="$WORK_DIR/kv-$node.status"
      if "$KV_CLI_BIN" \
        --endpoints="$(kv_endpoint "$node")" \
        --commands="$WORK_DIR/status.cmd" \
        --timeout-ms=500 \
        --max-retries=1 >"$output" 2>&1 &&
        grep -Fq "role=leader" "$output"; then
        leaders=$((leaders + 1))
      fi
    done
    if (( leaders == 1 )); then
      return 0
    fi
    sleep 0.2
  done
  return 1
}

find_kv_leaders() {
  : >"$WORK_DIR/leaders"
  printf 'status\n' >"$WORK_DIR/status.cmd"
  local node
  for node in 1 2 3; do
    [[ -n "${KV_PIDS[$node]:-}" ]] || continue
    local output="$WORK_DIR/kv-$node.status"
    if "$KV_CLI_BIN" \
      --endpoints="$(kv_endpoint "$node")" \
      --commands="$WORK_DIR/status.cmd" \
      --timeout-ms=500 \
      --max-retries=1 >"$output" 2>&1 &&
      grep -Fq "role=leader" "$output"; then
      echo "$node" >>"$WORK_DIR/leaders"
    fi
  done
}

wait_for_stable_kv_leader() {
  local candidate=""
  local stable=0
  local deadline=$((SECONDS + WAIT_TIMEOUT_SECONDS))
  while (( SECONDS < deadline )); do
    find_kv_leaders
    if [[ "$(wc -l <"$WORK_DIR/leaders")" == "1" ]]; then
      local current
      current=$(head -n 1 "$WORK_DIR/leaders")
      if [[ "$current" == "$candidate" ]]; then
        stable=$((stable + 1))
      else
        candidate=$current
        stable=1
      fi
      if (( stable >= 5 )); then
        echo "$candidate"
        return 0
      fi
    else
      candidate=""
      stable=0
    fi
    sleep 0.2
  done
  return 1
}

wait_for_new_kv_leader() {
  local old_leader=$1
  local deadline=$((SECONDS + WAIT_TIMEOUT_SECONDS))
  while (( SECONDS < deadline )); do
    find_kv_leaders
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

wait_for_file() {
  local path=$1
  local process_pid=${2:-}
  local deadline=$((SECONDS + WAIT_TIMEOUT_SECONDS))
  while (( SECONDS < deadline )); do
    [[ -f "$path" ]] && return 0
    if [[ -n "$process_pid" ]] &&
       ! kill -0 "$process_pid" 2>/dev/null; then
      return 2
    fi
    sleep 0.1
  done
  return 1
}

wait_for_proxy() {
  local key="tradebridge:f3.3:$ROUND:ready"
  local deadline=$((SECONDS + WAIT_TIMEOUT_SECONDS))
  while (( SECONDS < deadline )); do
    if [[ "$(redis-cli -h 127.0.0.1 -p "$PROXY_PORT" \
          --raw SET "$key" ready 2>/dev/null || true)" == "OK" ]] &&
       [[ "$(redis-cli -h 127.0.0.1 -p "$PROXY_PORT" \
          --raw GET "$key" 2>/dev/null || true)" == "ready" ]]; then
      return 0
    fi
    sleep 0.2
  done
  return 1
}

find_pd_leader() {
  "$BRIDGE_BIN" \
    --probe-pd \
    --pd-endpoints="$PD_ENDPOINTS" 2>/dev/null
}

dump_logs() {
  local file
  for file in "$LOG_DIR"/*.log; do
    [[ -f "$file" ]] || continue
    echo "===== $(basename "$file") =====" >&2
    tail -n 100 "$file" >&2 || true
  done
}

start_round() {
  ROUND_DIR="$CHAOS_RUN_DIR/round-$ROUND"
  PD_DATA_DIR="$ROUND_DIR/pd-data"
  KV_DATA_DIR="$ROUND_DIR/kv-data"
  LOG_DIR="$ROUND_DIR/logs"
  WORK_DIR="$ROUND_DIR/work"
  PID_DIR="$ROUND_DIR/pids"
  mkdir -p "$PD_DATA_DIR" "$KV_DATA_DIR" \
    "$LOG_DIR" "$WORK_DIR" "$PID_DIR"
  CLEANED=0
  PD_PIDS=()
  KV_PIDS=()
  AGENT_PID=""
  PROXY_PID=""
  STAGE1_PID=""
  STAGE2_PID=""

  local node
  for node in 1 2 3; do
    port_is_used "$(pd_port "$node")" &&
      die "PD port $(pd_port "$node") is already in use"
    port_is_used "$(kv_port "$node")" &&
      die "KV port $(kv_port "$node") is already in use"
  done
  port_is_used "$PROXY_PORT" &&
    die "Proxy port $PROXY_PORT is already in use"

  PD_PEERS=""
  PD_ENDPOINTS=""
  KV_PEERS=""
  for node in 1 2 3; do
    [[ -z "$PD_PEERS" ]] || PD_PEERS+=","
    PD_PEERS+="$node@$(pd_endpoint "$node")"
    [[ -z "$PD_ENDPOINTS" ]] || PD_ENDPOINTS+=","
    PD_ENDPOINTS+="$(pd_endpoint "$node")"
    [[ -z "$KV_PEERS" ]] || KV_PEERS+=","
    KV_PEERS+="$node@$(kv_endpoint "$node")"
  done
}

start_pd() {
  local node=$1
  local data_dir="$PD_DATA_DIR/node$node"
  mkdir -p "$data_dir"
  "$PD_SERVER_BIN" \
    --node-id="$node" \
    --listen="$(pd_endpoint "$node")" \
    --peers="$PD_PEERS" \
    --data-dir="$data_dir" \
    --max-replicas=3 \
    --schedule-interval-ms=100 \
    --store-heartbeat-timeout-ms=1500 \
    --max-pending-operators=64 \
    --tso-lease-window-ms=3000 \
    --balance-tolerance=1000000 \
    --max-region-size-bytes=1073741824 \
    --max-region-write-qps=0 \
    >"$LOG_DIR/pd-$node.log" 2>&1 &
  PD_PIDS[$node]=$!
  echo "${PD_PIDS[$node]}" >"$PID_DIR/pd-$node.pid"
}

start_kv() {
  local node=$1
  local data_dir="$KV_DATA_DIR/node$node"
  mkdir -p "$data_dir"
  "$KV_SERVER_BIN" \
    --id="$node" \
    --addr="$(kv_endpoint "$node")" \
    --listen-ip=127.0.0.1 \
    --peers="$KV_PEERS" \
    --voters=1,2,3 \
    --data-dir="$data_dir" \
    --config="$KV_CONFIG" \
    >"$LOG_DIR/kv-$node.log" 2>&1 &
  KV_PIDS[$node]=$!
  echo "${KV_PIDS[$node]}" >"$PID_DIR/kv-$node.pid"
}

start_storage_cluster() {
  local node
  for node in 1 2 3; do
    start_pd "$node"
  done
  for node in 1 2 3; do
    start_kv "$node"
  done
  wait_for_kv_cluster || die "RaftKV cluster did not become ready"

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

  local pd_leader
  pd_leader=$(find_pd_leader) ||
    die "no RaftPD leader is available"
  "$PROXY_BIN" \
    --pd="$pd_leader" \
    --listen-ip=127.0.0.1 \
    --port="$PROXY_PORT" \
    --rate-capacity=10000000 \
    --rate-refill=10000000 \
    --lock-ttl-ms=5000 \
    >"$LOG_DIR/proxy.log" 2>&1 &
  PROXY_PID=$!
  echo "$PROXY_PID" >"$PID_DIR/proxy.pid"
  wait_for_proxy || die "RaftProxy did not become ready"
  sleep 2
}

for ROUND in $(seq 1 "$ROUNDS"); do
  start_round
  log "round $ROUND/$ROUNDS starting in $ROUND_DIR"
  start_storage_cluster
  stage_args=(
    "--pd-endpoints=$PD_ENDPOINTS"
    "--proxy-host=127.0.0.1"
    "--proxy-port=$PROXY_PORT"
    "--kv-host=127.0.0.1"
    "--kv-port=$(kv_port 1)"
    "--database=$DATABASE"
    "--start-date=$START_DATE"
    "--end-date=$END_DATE"
    "--stock-code=$STOCK_CODE"
    "--symbol-id=$SYMBOL_ID"
    "--orders=$ORDERS"
    "--snapshot-interval=$SNAPSHOT_INTERVAL"
  )

  LEADER_READY="$WORK_DIR/leader-fault-ready"
  LEADER_DONE="$WORK_DIR/leader-fault-done"
  CRASH_READY="$WORK_DIR/process-crash-ready"

  "$BRIDGE_BIN" \
    "${stage_args[@]}" \
    --chaos-stage1 \
    --stage1-end="$STAGE1_END" \
    --leader-fault-order="$LEADER_FAULT_ORDER" \
    --leader-fault-ready="$LEADER_READY" \
    --leader-fault-done="$LEADER_DONE" \
    --process-crash-ready="$CRASH_READY" \
    >"$LOG_DIR/tradebridge-stage1.log" 2>&1 &
  STAGE1_PID=$!
  echo "$STAGE1_PID" >"$PID_DIR/tradebridge-stage1.pid"

  wait_for_file "$LEADER_READY" "$STAGE1_PID" || {
    dump_logs
    die "round $ROUND did not reach leader fault barrier"
  }
  FAILED_LEADER=$(wait_for_stable_kv_leader) || {
    dump_logs
    die "round $ROUND could not identify a stable KV leader"
  }
  FAILED_PID=${KV_PIDS[$FAILED_LEADER]:-}
  [[ -n "$FAILED_PID" ]] ||
    die "round $ROUND leader pid is missing"
  kill -9 "$FAILED_PID"
  wait "$FAILED_PID" 2>/dev/null || true
  KV_PIDS[$FAILED_LEADER]=""
  NEW_LEADER=$(wait_for_new_kv_leader "$FAILED_LEADER") || {
    dump_logs
    die "round $ROUND did not elect a new KV leader"
  }
  printf 'failed=%s\nnew=%s\n' \
    "$FAILED_LEADER" "$NEW_LEADER" >"$LEADER_DONE"
  stage_args[4]="--kv-port=$(kv_port "$NEW_LEADER")"
  log "round $ROUND KV leader killed: $FAILED_LEADER -> $NEW_LEADER"

  wait_for_file "$CRASH_READY" "$STAGE1_PID" || {
    dump_logs
    die "round $ROUND TradeBridge did not reach process crash barrier"
  }
  kill -9 "$STAGE1_PID"
  wait "$STAGE1_PID" 2>/dev/null || true
  STAGE1_PID=""
  log "round $ROUND TradeBridge stage 1 killed after snapshots"

  ROUND_RESULT="$ROUND_DIR/result.json"
  "$BRIDGE_BIN" \
    "${stage_args[@]}" \
    --chaos-stage2 \
    --order-start="$STAGE1_END" \
    --result-file="$ROUND_RESULT" \
    >"$LOG_DIR/tradebridge-stage2.log" 2>&1 &
  STAGE2_PID=$!
  echo "$STAGE2_PID" >"$PID_DIR/tradebridge-stage2.pid"

  if ! wait "$STAGE2_PID"; then
    STAGE2_PID=""
    dump_logs
    die "round $ROUND TradeBridge stage 2 failed"
  fi
  STAGE2_PID=""
  grep -Fq '"result": "PASS"' "$ROUND_RESULT" || {
    dump_logs
    die "round $ROUND audit is not PASS"
  }
  grep -Fq '"inv_4_volume": true' "$ROUND_RESULT" ||
    die "round $ROUND INV-4 failed"
  grep -Fq '"eod_ok": true' "$ROUND_RESULT" ||
    die "round $ROUND EOD reconciliation failed"

  {
    echo "round=$ROUND"
    echo "leader_failed=$FAILED_LEADER"
    echo "leader_new=$NEW_LEADER"
    echo "stage1_barrier=$(tr '\n' ' ' <"$CRASH_READY")"
    grep -E '"(orders_submitted|orders_accepted|trade_count|match_journals|match_snapshots|feed_gaps|inv_[1-4]_[^"]+|eod_[^"]+|result)"' \
      "$ROUND_RESULT" || true
  } >"$WORK_DIR/report.txt"
  cat "$WORK_DIR/report.txt"

  cleanup_round
  sleep 0.5
done

printf '%s\n' \
  '{' \
  '  "feature": "F3.3",' \
  "  \"rounds\": $ROUNDS," \
  "  \"orders_per_round\": $ORDERS," \
  "  \"leader_fault_order\": $LEADER_FAULT_ORDER," \
  "  \"process_crash_order\": $STAGE1_END," \
  "  \"snapshot_interval\": $SNAPSHOT_INTERVAL," \
  '  "result": "PASS"' \
  '}' >"$CHAOS_RUN_DIR/result.json"

if [[ "$RESULT_FILE" != "$CHAOS_RUN_DIR/result.json" ]]; then
  mkdir -p "$(dirname -- "$RESULT_FILE")"
  cp "$CHAOS_RUN_DIR/result.json" "$RESULT_FILE"
fi

log "F3.3 PASS rounds=$ROUNDS orders=$ORDERS"
log "run directory: $CHAOS_RUN_DIR"
log "result file: $RESULT_FILE"
