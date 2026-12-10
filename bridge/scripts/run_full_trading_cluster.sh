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

PD_PORT_BASE=${PD_PORT_BASE:-23001}
KV_PORT_BASE=${KV_PORT_BASE:-24001}
PROXY_PORT=${PROXY_PORT:-26379}
ORDERS=${ORDERS:-10000}
WAIT_TIMEOUT_SECONDS=${WAIT_TIMEOUT_SECONDS:-90}
AUTO_BUILD=${AUTO_BUILD:-1}
DATABASE=${DATABASE:-"/home/hanwen/quant/data/databases/quant.duckdb"}
START_DATE=${START_DATE:-"2026-09-21"}
END_DATE=${END_DATE:-"2026-09-30"}
STOCK_CODE=${STOCK_CODE:-"SH600000"}
SYMBOL_ID=${SYMBOL_ID:-7}
RESULT_FILE=${RESULT_FILE:-"$ROOT_DIR/results/20261210-6.json"}

KV_SERVER_BIN=${KV_SERVER_BIN:-"$KV_BUILD_DIR/raftkv_server"}
KV_CLI_BIN=${KV_CLI_BIN:-"$KV_BUILD_DIR/raftkv_cli"}
PD_SERVER_BIN=${PD_SERVER_BIN:-"$PD_BUILD_DIR/raftpd_server"}
AGENT_BIN=${AGENT_BIN:-"$PD_BUILD_DIR/pd_kv_agent"}
PROXY_BIN=${PROXY_BIN:-"$PROXY_BUILD_DIR/raftproxy"}
BRIDGE_BIN=${BRIDGE_BIN:-"$BRIDGE_BUILD_DIR/tradebridge_cluster"}

while (($# > 0)); do
  case "$1" in
    --orders)
      ORDERS=$2
      shift 2
      ;;
    --result)
      RESULT_FILE=$2
      shift 2
      ;;
    --run-dir)
      RUN_DIR=$2
      shift 2
      ;;
    --no-build)
      AUTO_BUILD=0
      shift
      ;;
    --help|-h)
      sed -n '3,120p' "$0"
      exit 0
      ;;
    *)
      echo "unknown argument: $1" >&2
      exit 2
      ;;
  esac
done

if (( ORDERS < 2 || ORDERS % 2 != 0 )); then
  echo "ORDERS must be a positive even number >= 2" >&2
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
  echo "run directory: $RUN_DIR" >&2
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
  if owned_process "$pid" "$marker"; then
    kill -TERM "$pid" 2>/dev/null || true
  fi
}

PD_PIDS=()
KV_PIDS=()
AGENT_PID=""
PROXY_PID=""
BRIDGE_PID=""
CLEANED=0

cleanup() {
  if (( CLEANED )); then
    return
  fi
  CLEANED=1
  stop_pid "$BRIDGE_PID" "$BRIDGE_BIN"
  local current_proxy
  current_proxy=$(cat "$PID_DIR/proxy.pid" 2>/dev/null || true)
  stop_pid "${current_proxy:-$PROXY_PID}" "$PROXY_BIN"
  stop_pid "$AGENT_PID" "$AGENT_BIN"
  local node
  for node in 1 2 3; do
    stop_pid "${KV_PIDS[$node]:-}" "--data-dir=$KV_DATA_DIR/node$node"
  done
  for node in 1 2 3; do
    stop_pid "${PD_PIDS[$node]:-}" "--data-dir=$PD_DATA_DIR/node$node"
  done
}
trap cleanup EXIT INT TERM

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

if [[ -n "${RUN_DIR:-}" ]]; then
  if [[ -d "$RUN_DIR" &&
        -n "$(find "$RUN_DIR" -mindepth 1 -maxdepth 1 -print -quit)" ]]; then
    die "RUN_DIR must be empty: $RUN_DIR"
  fi
  mkdir -p "$RUN_DIR"
else
  mkdir -p "$ROOT_DIR/results"
  RUN_DIR=$(mktemp -d "$ROOT_DIR/results/full-cluster.XXXXXX")
fi

PD_DATA_DIR="$RUN_DIR/pd-data"
KV_DATA_DIR="$RUN_DIR/kv-data"
LOG_DIR="$RUN_DIR/logs"
WORK_DIR="$RUN_DIR/work"
PID_DIR="$RUN_DIR/pids"
mkdir -p "$PD_DATA_DIR" "$KV_DATA_DIR" \
  "$LOG_DIR" "$WORK_DIR" "$PID_DIR"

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
for node in 1 2 3; do
  [[ -z "$PD_PEERS" ]] || PD_PEERS+=","
  PD_PEERS+="$node@$(pd_endpoint "$node")"
  [[ -z "$PD_ENDPOINTS" ]] || PD_ENDPOINTS+=","
  PD_ENDPOINTS+="$(pd_endpoint "$node")"
done

KV_PEERS=""
for node in 1 2 3; do
  [[ -z "$KV_PEERS" ]] || KV_PEERS+=","
  KV_PEERS+="$node@$(kv_endpoint "$node")"
done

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
  log "started RaftPD node$node pid=${PD_PIDS[$node]}"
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
    --rpc-io-threads=2 \
    >"$LOG_DIR/kv-$node.log" 2>&1 &
  KV_PIDS[$node]=$!
  echo "${KV_PIDS[$node]}" >"$PID_DIR/kv-$node.pid"
  log "started RaftKV node$node pid=${KV_PIDS[$node]}"
}

kv_status_line() {
  local endpoint=$1
  local output_file=$2
  "$KV_CLI_BIN" \
    --endpoints="$endpoint" \
    --commands="$WORK_DIR/status.cmd" \
    --timeout-ms=500 \
    --max-retries=1 >"$output_file" 2>&1
}

wait_for_kv_cluster() {
  printf 'status\n' >"$WORK_DIR/status.cmd"
  local deadline=$((SECONDS + WAIT_TIMEOUT_SECONDS))
  while (( SECONDS < deadline )); do
    local leaders=0
    local node
    for node in 1 2 3; do
      local output_file="$WORK_DIR/kv-$node.status"
      if kv_status_line "$(kv_endpoint "$node")" "$output_file" &&
         grep -Fq "role=leader" "$output_file"; then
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

wait_for_proxy() {
  local deadline=$((SECONDS + WAIT_TIMEOUT_SECONDS))
  local key="tradebridge:f3.2:ready"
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

start_proxy() {
  local pd_endpoint_url=$1
  "$PROXY_BIN" \
    --pd="$pd_endpoint_url" \
    --listen-ip=127.0.0.1 \
    --port="$PROXY_PORT" \
    --rate-capacity=10000000 \
    --rate-refill=10000000 \
    --lock-ttl-ms=5000 \
    >>"$LOG_DIR/proxy.log" 2>&1 &
  PROXY_PID=$!
  echo "$PROXY_PID" >"$PID_DIR/proxy.pid"
  PROXY_PD_ENDPOINT=$pd_endpoint_url
}

dump_logs() {
  local file
  for file in "$LOG_DIR"/*.log; do
    [[ -f "$file" ]] || continue
    echo "===== $(basename "$file") =====" >&2
    tail -n 80 "$file" >&2 || true
  done
}

log "starting full trading cluster in $RUN_DIR"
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

PD_LEADER=$(find_pd_leader) || die "no RaftPD leader is available"
: >"$LOG_DIR/proxy.log"
start_proxy "$PD_LEADER"
wait_for_proxy || die "RaftProxy did not become ready"
log "storage cluster and RaftProxy are ready"

"$BRIDGE_BIN" \
  --pd-endpoints="$PD_ENDPOINTS" \
  --proxy-host=127.0.0.1 \
  --proxy-port="$PROXY_PORT" \
  --kv-host=127.0.0.1 \
  --kv-port="$(kv_port 1)" \
  --database="$DATABASE" \
  --start-date="$START_DATE" \
  --end-date="$END_DATE" \
  --stock-code="$STOCK_CODE" \
  --symbol-id="$SYMBOL_ID" \
  --orders="$ORDERS" \
  --result-file="$RESULT_FILE" \
  >"$LOG_DIR/tradebridge.log" 2>&1 &
BRIDGE_PID=$!
echo "$BRIDGE_PID" >"$PID_DIR/tradebridge.pid"
log "started TradeBridge pid=$BRIDGE_PID orders=$ORDERS"

if ! wait "$BRIDGE_PID"; then
  BRIDGE_PID=""
  dump_logs
  die "TradeBridge failed"
fi
BRIDGE_PID=""

grep -Fq '"result": "PASS"' "$RESULT_FILE" ||
  die "audit result is not PASS: $RESULT_FILE"

{
  echo "F3.2 full trading cluster report"
  echo "result_file=$RESULT_FILE"
  echo "run_dir=$RUN_DIR"
  echo "orders=$ORDERS"
  grep -E '"(trade_count|accounts_loaded|feed_gaps|inv_[1-4]_[^"]+|result)"' \
    "$RESULT_FILE" || true
} | tee "$WORK_DIR/report.txt"

log "F3.2 PASS"
log "tradebridge log: $LOG_DIR/tradebridge.log"
log "audit result: $RESULT_FILE"
log "run directory: $RUN_DIR"
