#!/usr/bin/env bash

set -euo pipefail

SCRIPT_DIR=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
ROOT_DIR=$(cd -- "$SCRIPT_DIR/.." && pwd)
CONFIG_FILE=$ROOT_DIR/config/storage.conf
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
usage: storage_service.sh <command> [--config=PATH]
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
  echo "storage_service: $*" >&2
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

required_keys=(
  cluster.id raftkv.source raftkv.build raftkv.config
  raftpd.source raftpd.build raftpd.config
  raftproxy.build raftproxy.config agent.config
  pd.nodes kv.nodes kv.voters proxy.listen
  runtime.state_dir wait.timeout_seconds
)
allowed=" ${required_keys[*]} "
for key in "${!CFG[@]}"; do
  [[ "$allowed" == *" $key "* ]] ||
    die "unknown config key: $key"
done
for key in "${required_keys[@]}"; do
  [[ -n "${CFG[$key]+x}" ]] || die "missing config key: $key"
done

resolve_path() {
  local path=$1
  if [[ "$path" == /* ]]; then
    printf '%s' "$path"
  else
    realpath -m "$ROOT_DIR/$path"
  fi
}

CLUSTER_ID=${CFG[cluster.id]}
RAFTKV_SOURCE=$(resolve_path "${CFG[raftkv.source]}")
RAFTKV_BUILD=$(resolve_path "${CFG[raftkv.build]}")
RAFTKV_CONFIG=$(resolve_path "${CFG[raftkv.config]}")
RAFTPD_SOURCE=$(resolve_path "${CFG[raftpd.source]}")
RAFTPD_BUILD=$(resolve_path "${CFG[raftpd.build]}")
RAFTPD_CONFIG=$(resolve_path "${CFG[raftpd.config]}")
PROXY_BUILD=$(resolve_path "${CFG[raftproxy.build]}")
PROXY_CONFIG=$(resolve_path "${CFG[raftproxy.config]}")
AGENT_CONFIG=$(resolve_path "${CFG[agent.config]}")
STATE_DIR=$(resolve_path "${CFG[runtime.state_dir]}")
WAIT_TIMEOUT=${CFG[wait.timeout_seconds]}
PD_NODES=${CFG[pd.nodes]}
KV_NODES=${CFG[kv.nodes]}
KV_VOTERS=${CFG[kv.voters]}
PROXY_LISTEN=${CFG[proxy.listen]}
PID_DIR=$STATE_DIR/pids
LOG_DIR=$STATE_DIR/logs
PD_DATA_DIR=$STATE_DIR/pd-data
KV_DATA_DIR=$STATE_DIR/kv-data
INTERFACES_FILE=$STATE_DIR/interfaces.conf
FINGERPRINT_FILE=$STATE_DIR/topology.sha256

PD_SERVER_BIN=$RAFTPD_BUILD/raftpd_server
AGENT_BIN=$RAFTPD_BUILD/pd_kv_agent
KV_SERVER_BIN=$RAFTKV_BUILD/raftkv_server
KV_CLI_BIN=$RAFTKV_BUILD/raftkv_cli
PROXY_BIN=$PROXY_BUILD/raftproxy

[[ "$WAIT_TIMEOUT" =~ ^[0-9]+$ && "$WAIT_TIMEOUT" -gt 0 ]] ||
  die "wait.timeout_seconds must be positive"

parse_nodes() {
  local raw=$1
  local array_name=$2
  local -a entries
  IFS=',' read -r -a entries <<<"$raw"
  ((${#entries[@]} > 0)) || die "node list is empty"
  declare -g -A "$array_name"
  local -n nodes=$array_name
  local item id endpoint
  for item in "${entries[@]}"; do
    [[ "$item" == *@*:* ]] || die "invalid node entry: $item"
    id=${item%%@*}
    endpoint=${item#*@}
    [[ "$id" =~ ^[1-9][0-9]*$ ]] || die "invalid node id: $id"
    [[ -z "${nodes[$id]+x}" ]] || die "duplicate node id: $id"
    nodes[$id]=$endpoint
  done
}

declare -A PD_NODE_MAP=()
declare -A KV_NODE_MAP=()
parse_nodes "$PD_NODES" NODE_TMP
for id in "${!NODE_TMP[@]}"; do PD_NODE_MAP[$id]=${NODE_TMP[$id]}; done
unset NODE_TMP
parse_nodes "$KV_NODES" NODE_TMP
for id in "${!NODE_TMP[@]}"; do KV_NODE_MAP[$id]=${NODE_TMP[$id]}; done
unset NODE_TMP

PD_ENDPOINTS=$(printf '%s\n' "${PD_NODE_MAP[@]}" | paste -sd, -)
IFS=',' read -r -a KV_VOTER_ARRAY <<<"$KV_VOTERS"
for id in "${KV_VOTER_ARRAY[@]}"; do
  [[ -n "${KV_NODE_MAP[$id]+x}" ]] ||
    die "voter $id is not in kv.nodes"
done

PROXY_HOST=${PROXY_LISTEN%:*}
PROXY_PORT=${PROXY_LISTEN##*:}
[[ -n "$PROXY_HOST" && "$PROXY_PORT" =~ ^[1-9][0-9]*$ &&
   "$PROXY_PORT" -le 65535 ]] || die "invalid proxy.listen"

port_used() {
  local port=$1
  (echo >/dev/tcp/127.0.0.1/"$port") >/dev/null 2>&1
}

declare -A PIDS=()
declare -A PID_STARTS=()

process_start_time() {
  local pid=$1
  [[ -r /proc/$pid/stat ]] || return 1
  awk '{print $22}' "/proc/$pid/stat"
}

write_pid() {
  local name=$1
  local pid=$2
  local started
  started=$(process_start_time "$pid") || return 1
  printf '%s %s\n' "$pid" "$started" >"$PID_DIR/$name.pid"
}

load_pid() {
  local name=$1
  local file=$PID_DIR/$name.pid
  PIDS[$name]=""
  PID_STARTS[$name]=""
  if [[ -r "$file" ]]; then
    read -r pid started <"$file" || true
    PIDS[$name]=${pid:-}
    PID_STARTS[$name]=${started:-}
  fi
}

owned_pid() {
  local name=$1
  local marker=$2
  local pid=${PIDS[$name]:-}
  local started=${PID_STARTS[$name]:-}
  [[ -n "$pid" && "$pid" =~ ^[0-9]+$ &&
     -n "$started" && -r /proc/$pid/cmdline &&
     -r /proc/$pid/stat ]] ||
    return 1
  [[ "$(awk '{print $22}' "/proc/$pid/stat")" == "$started" ]] ||
    return 1
  tr '\0' '\n' </proc/$pid/cmdline | grep -Fq -- "$marker"
}

all_running() {
  local id
  for id in "${!PD_NODE_MAP[@]}"; do
    load_pid "pd-$id"
    owned_pid "pd-$id" "--data-dir=$PD_DATA_DIR/node$id" || return 1
  done
  for id in "${!KV_NODE_MAP[@]}"; do
    load_pid "kv-$id"
    owned_pid "kv-$id" "--data-dir=$KV_DATA_DIR/node$id" || return 1
  done
  load_pid agent
  owned_pid agent "--config=$AGENT_CONFIG" || return 1
  load_pid proxy
  owned_pid proxy "--config=$PROXY_CONFIG" || return 1
}

stop_pid() {
  local name=$1
  local marker=$2
  local pid=${PIDS[$name]:-}
  owned_pid "$name" "$marker" || return 0
  kill -TERM "$pid" 2>/dev/null || true
  local attempt
  for attempt in $(seq 1 100); do
    kill -0 "$pid" 2>/dev/null || break
    sleep 0.1
  done
  if kill -0 "$pid" 2>/dev/null && owned_pid "$name" "$marker"; then
    kill -KILL "$pid" 2>/dev/null || true
  fi
  wait "$pid" 2>/dev/null || true
  rm -f "$PID_DIR/$name.pid"
}

stop_stack() {
  local id
  load_pid proxy
  stop_pid proxy "--config=$PROXY_CONFIG"
  load_pid agent
  stop_pid agent "--config=$AGENT_CONFIG"
  while IFS= read -r id; do
    [[ -n "$id" ]] || continue
    load_pid "kv-$id"
    stop_pid "kv-$id" "--data-dir=$KV_DATA_DIR/node$id"
  done < <(printf '%s\n' "${!KV_NODE_MAP[@]}" | sort -nr)
  while IFS= read -r id; do
    [[ -n "$id" ]] || continue
    load_pid "pd-$id"
    stop_pid "pd-$id" "--data-dir=$PD_DATA_DIR/node$id"
  done < <(printf '%s\n' "${!PD_NODE_MAP[@]}" | sort -nr)
  rm -f "$INTERFACES_FILE"
}

build_stack() {
  source /home/devtools/env.sh
  cmake -S "$RAFTKV_SOURCE" -B "$RAFTKV_BUILD" -G Ninja \
    -DVCPKG_MANIFEST_INSTALL=OFF
  cmake --build "$RAFTKV_BUILD" \
    --target raftkv_server raftkv_cli -j 4
  cmake -S "$RAFTPD_SOURCE" -B "$RAFTPD_BUILD" -G Ninja \
    -DVCPKG_MANIFEST_INSTALL=OFF \
    -DRAFTKV_SOURCE_DIR="$RAFTKV_SOURCE"
  cmake --build "$RAFTPD_BUILD" \
    --target raftpd_server pd_kv_agent -j 4
  cmake -S "$ROOT_DIR" -B "$PROXY_BUILD" -G Ninja \
    -DVCPKG_MANIFEST_INSTALL=OFF \
    -DRAFTKV_SOURCE_DIR="$RAFTKV_SOURCE" \
    -DRAFTPD_SOURCE_DIR="$RAFTPD_SOURCE"
  cmake --build "$PROXY_BUILD" --target raftproxy -j 4
}

validate_stack() {
  local path
  for path in "$RAFTKV_CONFIG" "$RAFTPD_CONFIG" \
      "$PROXY_CONFIG" "$AGENT_CONFIG"; do
    [[ -r "$path" ]] || die "config is not readable: $path"
  done
  for path in "$PD_SERVER_BIN" "$AGENT_BIN" "$KV_SERVER_BIN" \
      "$KV_CLI_BIN" "$PROXY_BIN"; do
    [[ -x "$path" ]] || die "binary is not executable: $path"
  done
  command -v redis-cli >/dev/null 2>&1 ||
    die "redis-cli is required"
}

print_plan() {
  echo "cluster_id=$CLUSTER_ID"
  echo "pd_nodes=$PD_NODES"
  echo "kv_nodes=$KV_NODES"
  echo "kv_voters=$KV_VOTERS"
  echo "pd_to_agent=$PD_ENDPOINTS"
  echo "pd_to_proxy=$PD_ENDPOINTS"
  echo "kv_to_agent=$KV_NODES"
  echo "proxy_listen=$PROXY_LISTEN"
  echo "interfaces_file=$INTERFACES_FILE"
}

wait_for_stack() {
  printf 'status\n' >"$STATE_DIR/status.cmd"
  local deadline=$((SECONDS + WAIT_TIMEOUT))
  while ((SECONDS < deadline)); do
    if ! all_running; then
      sleep 0.2
      continue
    fi
    local leaders=0
    local id output
    local kv_ready=1
    for id in "${!KV_NODE_MAP[@]}"; do
      output=$("$KV_CLI_BIN" \
        --endpoints="${KV_NODE_MAP[$id]}" \
        --commands="$STATE_DIR/status.cmd" \
        --timeout-ms=500 --max-retries=1 2>/dev/null || true)
      if [[ "$output" != *"running=true"* ]]; then
        kv_ready=0
        break
      fi
      [[ "$output" == *"role=leader"* ]] && leaders=$((leaders + 1))
    done
    if ((kv_ready && leaders == 1)) &&
       [[ "$(redis-cli -h "$PROXY_HOST" -p "$PROXY_PORT" \
          --raw SET "__storage_ready__" ready 2>/dev/null || true)" == "OK" ]] &&
       [[ "$(redis-cli -h "$PROXY_HOST" -p "$PROXY_PORT" \
          --raw GET "__storage_ready__" 2>/dev/null || true)" == "ready" ]]; then
      redis-cli -h "$PROXY_HOST" -p "$PROXY_PORT" \
        DEL "__storage_ready__" >/dev/null 2>&1 || true
      return 0
    fi
    sleep 0.2
  done
  return 1
}

topology_fingerprint() {
  printf 'cluster=%s\npd=%s\nkv=%s\nvoters=%s\nproxy=%s\n' \
    "$CLUSTER_ID" "$PD_NODES" "$KV_NODES" "$KV_VOTERS" \
    "$PROXY_LISTEN" | sha256sum | awk '{print $1}'
}

check_ports() {
  local id port
  for id in "${!PD_NODE_MAP[@]}"; do
    port=${PD_NODE_MAP[$id]##*:}
    if port_used "$port"; then
      die "PD port is in use: $port"
    fi
  done
  for id in "${!KV_NODE_MAP[@]}"; do
    port=${KV_NODE_MAP[$id]##*:}
    if port_used "$port"; then
      die "KV port is in use: $port"
    fi
  done
  if port_used "$PROXY_PORT"; then
    die "Proxy port is in use: $PROXY_PORT"
  fi
}

start_stack() {
  validate_stack
  mkdir -p "$PID_DIR" "$LOG_DIR" "$PD_DATA_DIR" "$KV_DATA_DIR"
  exec 9>"$STATE_DIR/control.lock"
  flock -n 9 || die "storage service is already being controlled"
  if all_running; then
    echo "storage service is already running"
    return 0
  fi
  stop_stack >/dev/null 2>&1 || true
  check_ports
  local fingerprint
  fingerprint=$(topology_fingerprint)
  if [[ -r "$FINGERPRINT_FILE" &&
        "$(<"$FINGERPRINT_FILE")" != "$fingerprint" ]]; then
    die "topology changed for existing data directory; stop and remove $STATE_DIR manually"
  fi
  printf '%s\n' "$fingerprint" >"$FINGERPRINT_FILE"

  local started=0
  rollback() {
    if ((started)); then
      stop_stack >/dev/null 2>&1 || true
    fi
  }
  trap 'rollback; exit 1' INT TERM

  local id
  for id in "${!PD_NODE_MAP[@]}"; do
    mkdir -p "$PD_DATA_DIR/node$id"
    setsid "$PD_SERVER_BIN" \
      --config="$RAFTPD_CONFIG" \
      --node-id="$id" \
      --listen="${PD_NODE_MAP[$id]}" \
      --peers="$PD_NODES" \
      --data-dir="$PD_DATA_DIR/node$id" \
      9>&- \
      >>"$LOG_DIR/pd-$id.log" 2>&1 &
    write_pid "pd-$id" "$!"
    started=1
  done
  for id in "${!KV_NODE_MAP[@]}"; do
    mkdir -p "$KV_DATA_DIR/node$id"
    setsid "$KV_SERVER_BIN" \
      --config="$RAFTKV_CONFIG" \
      --id="$id" \
      --addr="${KV_NODE_MAP[$id]}" \
      --listen-ip=127.0.0.1 \
      --peers="$KV_NODES" \
      --voters="$KV_VOTERS" \
      --data-dir="$KV_DATA_DIR/node$id" \
      9>&- \
      >>"$LOG_DIR/kv-$id.log" 2>&1 &
    write_pid "kv-$id" "$!"
  done
  sleep 0.5
  setsid "$AGENT_BIN" \
    --config="$AGENT_CONFIG" \
    --pd-endpoints="$PD_ENDPOINTS" \
    --kv-nodes="$KV_NODES" \
    9>&- \
    >>"$LOG_DIR/agent.log" 2>&1 &
  write_pid agent "$!"
  setsid "$PROXY_BIN" \
    --config="$PROXY_CONFIG" \
    --pd-endpoints="$PD_ENDPOINTS" \
    --listen-ip="$PROXY_HOST" \
    --port="$PROXY_PORT" \
    9>&- \
    >>"$LOG_DIR/proxy.log" 2>&1 &
  write_pid proxy "$!"

  if ! wait_for_stack; then
    for log in "$LOG_DIR"/*.log; do
      [[ -f "$log" ]] || continue
      echo "===== $log =====" >&2
      tail -n 40 "$log" >&2 || true
    done
    rollback
    exit 1
  fi
  trap - INT TERM
  local interface_revision
  interface_revision=$((16#${fingerprint:0:15}))
  printf 'schema_version=1\ncluster_id=%s\ninterface_revision=%s\npd_endpoints=%s\nkv_endpoints=%s\nproxy_endpoint=%s\n' \
    "$CLUSTER_ID" "$interface_revision" "$PD_ENDPOINTS" \
    "$(printf '%s\n' "${KV_NODE_MAP[@]}" | paste -sd, -)" \
    "$PROXY_LISTEN" >"$INTERFACES_FILE.tmp"
  mv "$INTERFACES_FILE.tmp" "$INTERFACES_FILE"
  echo "storage service started"
  print_plan
}

status_stack() {
  local ok=0 id
  for id in "${!PD_NODE_MAP[@]}"; do
    load_pid "pd-$id"
    if owned_pid "pd-$id" "--data-dir=$PD_DATA_DIR/node$id"; then
      echo "pd-$id=RUNNING pid=${PIDS[pd-$id]} endpoint=${PD_NODE_MAP[$id]}"
    else
      echo "pd-$id=STOPPED"
      ok=1
    fi
  done
  for id in "${!KV_NODE_MAP[@]}"; do
    load_pid "kv-$id"
    if owned_pid "kv-$id" "--data-dir=$KV_DATA_DIR/node$id"; then
      echo "kv-$id=RUNNING pid=${PIDS[kv-$id]} endpoint=${KV_NODE_MAP[$id]}"
    else
      echo "kv-$id=STOPPED"
      ok=1
    fi
  done
  load_pid agent
  if owned_pid agent "--config=$AGENT_CONFIG"; then
    echo "agent=RUNNING pid=${PIDS[agent]}"
  else
    echo "agent=STOPPED"
    ok=1
  fi
  load_pid proxy
  if owned_pid proxy "--config=$PROXY_CONFIG"; then
    echo "proxy=RUNNING pid=${PIDS[proxy]} endpoint=$PROXY_LISTEN"
  else
    echo "proxy=STOPPED"
    ok=1
  fi
  if [[ -r "$INTERFACES_FILE" ]]; then
    echo "interfaces=READY file=$INTERFACES_FILE"
  else
    echo "interfaces=MISSING file=$INTERFACES_FILE"
    ok=1
  fi
  return $ok
}

case "$COMMAND" in
  build)
    build_stack
    ;;
  validate)
    validate_stack
    print_plan
    ;;
  plan)
    print_plan
    ;;
  start)
    start_stack
    ;;
  status)
    status_stack
    ;;
  stop)
    mkdir -p "$STATE_DIR"
    exec 9>"$STATE_DIR/control.lock"
    flock -n 9 || die "storage service is already being controlled"
    stop_stack
    echo "storage service stopped"
    ;;
  restart)
    mkdir -p "$STATE_DIR"
    exec 9>"$STATE_DIR/control.lock"
    flock -n 9 || die "storage service is already being controlled"
    stop_stack
    exec 9>&-
    "$0" start --config="$CONFIG_FILE"
    ;;
esac
