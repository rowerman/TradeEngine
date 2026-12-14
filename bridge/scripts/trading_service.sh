#!/usr/bin/env bash

set -euo pipefail

SCRIPT_DIR=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
ROOT_DIR=$(cd -- "$SCRIPT_DIR/.." && pwd)
WORKSPACE_DIR=$(cd -- "$ROOT_DIR/../.." && pwd)
CONFIG_FILE=$ROOT_DIR/config/trading_service.conf
BUILD_DIR=${BUILD_DIR:-"$ROOT_DIR/build-integrated"}
STATE_DIR=${STATE_DIR:-"$ROOT_DIR/var/tradecore"}
COMMAND=${1:-}
if (($# > 1)); then
  shift
  while (($# > 0)); do
    case "$1" in
      --config=*)
        CONFIG_FILE=${1#--config=}
        shift
        ;;
      --config)
        CONFIG_FILE=${2:?--config requires a path}
        shift 2
        ;;
      --help|-h)
        break
        ;;
      *)
        echo "unknown argument: $1" >&2
        exit 2
        ;;
    esac
  done
fi

usage() {
  cat <<'EOF'
usage: trading_service.sh <command> [--config=PATH]
commands: build, validate, plan, start, status, stop, restart
EOF
}

case "$COMMAND" in
  ""|--help|-h)
    usage
    exit 0
    ;;
  build|validate|plan|start|status|stop|restart)
    ;;
  *)
    echo "unknown command: $COMMAND" >&2
    usage >&2
    exit 2
    ;;
esac

die() {
  echo "trading_service: $*" >&2
  exit 1
}

trim() {
  local value=$1
  value=${value#"${value%%[![:space:]]*}"}
  value=${value%"${value##*[![:space:]]}"}
  printf '%s' "$value"
}

declare -A CFG=()
while IFS= read -r line || [[ -n "$line" ]]; do
  line=$(trim "$line")
  [[ -z "$line" || ${line:0:1} == "#" ]] && continue
  [[ "$line" == *=* ]] || die "config line has no '=': $line"
  key=$(trim "${line%%=*}")
  value=$(trim "${line#*=}")
  [[ -n "$key" && -n "$value" ]] || die "config key/value is empty"
  [[ -z "${CFG[$key]+x}" ]] || die "duplicate config key: $key"
  CFG[$key]=$value
done <"$CONFIG_FILE"

allowed=" storage_interface listen_ip listen_port database start_date end_date stock_code symbol_id buyer_cash seller_qty snapshot_interval "
for key in "${!CFG[@]}"; do
  [[ "$allowed" == *" $key "* ]] ||
    die "unknown config key: $key"
done
for key in storage_interface listen_ip listen_port database; do
  [[ -n "${CFG[$key]+x}" ]] || die "missing config key: $key"
done

CONFIG_DIR=$(cd -- "$(dirname -- "$CONFIG_FILE")" && pwd)
resolve_from_config() {
  local path=$1
  if [[ "$path" == /* ]]; then
    realpath -m "$path"
  else
    realpath -m "$CONFIG_DIR/$path"
  fi
}

STORAGE_INTERFACE=$(resolve_from_config "${CFG[storage_interface]}")
LISTEN_IP=${CFG[listen_ip]}
LISTEN_PORT=${CFG[listen_port]}
ENDPOINT=$LISTEN_IP:$LISTEN_PORT
PID_DIR=$STATE_DIR/pids
LOG_DIR=$STATE_DIR/logs
PID_FILE=$PID_DIR/tradecore.pid
LOG_FILE=$LOG_DIR/tradecore.log

TRADECORE_BIN=$BUILD_DIR/tradecore_server
CLI_BIN=$BUILD_DIR/trade_core_cli

[[ "$LISTEN_PORT" =~ ^[1-9][0-9]*$ && "$LISTEN_PORT" -le 65535 ]] ||
  die "listen_port is invalid"

port_used() {
  (echo >/dev/tcp/"$LISTEN_IP"/"$LISTEN_PORT") >/dev/null 2>&1
}

process_start_time() {
  local pid=$1
  [[ -r /proc/$pid/stat ]] || return 1
  awk '{print $22}' "/proc/$pid/stat"
}

load_pid() {
  PID=""
  PID_START=""
  if [[ -r "$PID_FILE" ]]; then
    read -r pid started <"$PID_FILE" || true
    PID=${pid:-}
    PID_START=${started:-}
  fi
}

owned_pid() {
  local pid=${1:-}
  [[ -n "$pid" && "$pid" =~ ^[0-9]+$ && -n "${PID_START:-}" &&
     -r /proc/$pid/cmdline && -r /proc/$pid/stat ]] ||
    return 1
  [[ "$(awk '{print $22}' "/proc/$pid/stat")" == "$PID_START" ]] ||
    return 1
  tr '\0' '\n' </proc/$pid/cmdline |
    grep -Fq -- "--service-config=$CONFIG_FILE"
}

build_service() {
  source /home/devtools/env.sh
  cmake -S "$ROOT_DIR" -B "$BUILD_DIR" -G Ninja \
    -DRAFTKV_SOURCE_DIR="$WORKSPACE_DIR/Raft/RaftKV" \
    -DRAFTPD_SOURCE_DIR="$WORKSPACE_DIR/Raft/RaftPD"
  cmake --build "$BUILD_DIR" \
    --target tradecore_server trade_core_cli -j 4
}

validate_service() {
  [[ -r "$CONFIG_FILE" ]] ||
    die "config is not readable: $CONFIG_FILE"
  [[ -r "$STORAGE_INTERFACE" ]] ||
    die "storage interfaces are not ready: $STORAGE_INTERFACE"
  [[ -x "$TRADECORE_BIN" ]] ||
    die "tradecore_server is not executable: $TRADECORE_BIN"
  [[ -x "$CLI_BIN" ]] ||
    die "trade_core_cli is not executable: $CLI_BIN"
  load_pid
  if ! owned_pid "$PID" && port_used; then
    die "trade core port is already in use: $ENDPOINT"
  fi
}

print_plan() {
  echo "config=$CONFIG_FILE"
  echo "storage_interface=$STORAGE_INTERFACE"
  echo "listen=$ENDPOINT"
  echo "storage_connections=derived_from_interface_file"
  echo "business_config_write=rg/cfg/risk_rules through raftkv transaction"
}

start_service() {
  validate_service
  mkdir -p "$PID_DIR" "$LOG_DIR"
  exec 9>"$STATE_DIR/control.lock"
  flock -n 9 || die "trade core is already being controlled"
  load_pid
  if owned_pid "$PID"; then
    echo "trade core is already running pid=$PID"
    status_service
    return 0
  fi
  rm -f "$PID_FILE"
  setsid "$TRADECORE_BIN" \
    --service-config="$CONFIG_FILE" \
    9>&- \
    >>"$LOG_FILE" 2>&1 &
  local pid=$!
  local started
  started=$(process_start_time "$pid") ||
    die "trade core exited immediately"
  printf '%s %s\n' "$pid" "$started" >"$PID_FILE"
  local deadline=$((SECONDS + 90))
  while ((SECONDS < deadline)); do
    if ! kill -0 "$pid" 2>/dev/null; then
      echo "===== $LOG_FILE =====" >&2
      tail -n 80 "$LOG_FILE" >&2 || true
      rm -f "$PID_FILE"
      die "trade core exited during startup"
    fi
    if "$CLI_BIN" --endpoint="$ENDPOINT" status \
        >/dev/null 2>&1; then
      echo "trade core started pid=$pid endpoint=$ENDPOINT"
      return 0
    fi
    sleep 0.2
  done
  kill -TERM "$pid" 2>/dev/null || true
  rm -f "$PID_FILE"
  die "trade core did not become ready"
}

status_service() {
  load_pid
  if ! owned_pid "$PID"; then
    echo "tradecore=STOPPED"
    return 1
  fi
  echo "tradecore_pid=$PID"
  if [[ -x "$CLI_BIN" ]]; then
    "$CLI_BIN" --endpoint="$ENDPOINT" status
    return $?
  fi
  echo "tradecore_cli=MISSING"
  return 1
}

stop_service() {
  load_pid
  if ! owned_pid "$PID"; then
    rm -f "$PID_FILE"
    echo "trade core is already stopped"
    return 0
  fi
  kill -TERM "$PID" 2>/dev/null || true
  local attempt
  for attempt in $(seq 1 600); do
    kill -0 "$PID" 2>/dev/null || break
    sleep 0.1
  done
  if kill -0 "$PID" 2>/dev/null && owned_pid "$PID"; then
    kill -KILL "$PID" 2>/dev/null || true
  fi
  rm -f "$PID_FILE"
  echo "trade core stopped"
}

case "$COMMAND" in
  build)
    build_service
    ;;
  validate)
    validate_service
    print_plan
    ;;
  plan)
    print_plan
    ;;
  start)
    start_service
    ;;
  status)
    status_service
    ;;
  stop)
    mkdir -p "$STATE_DIR"
    exec 9>"$STATE_DIR/control.lock"
    flock -n 9 || die "trade core is already being controlled"
    stop_service
    ;;
  restart)
    mkdir -p "$STATE_DIR"
    exec 9>"$STATE_DIR/control.lock"
    flock -n 9 || die "trade core is already being controlled"
    stop_service
    exec 9>&-
    "$0" start --config="$CONFIG_FILE"
    ;;
esac
