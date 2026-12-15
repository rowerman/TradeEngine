#!/usr/bin/env bash

set -euo pipefail

SCRIPT_DIR=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
BRIDGE_DIR=$(cd -- "$SCRIPT_DIR/.." && pwd)
ENGINE_ROOT=$(cd -- "$BRIDGE_DIR/.." && pwd)

BUILD_DIR=${TELEMETRY_BASELINE_BUILD_DIR:-"$ENGINE_ROOT/build/phase1-latency-baseline"}
OUTPUT_DIR=${OUTPUT_DIR:-"$BRIDGE_DIR/results"}
ORDERS=${ORDERS:-500000}
CORE=${CORE:-}
REALTIME_PRIORITY=${REALTIME_PRIORITY:-20}
AUTO_BUILD=${AUTO_BUILD:-1}

usage() {
  cat <<'EOF'
Usage: bridge/scripts/run_latency_baseline.sh [options]

Run the 500000-command MatchCore baseline in default and pinned+locked modes.

Options:
  --orders N               command count, multiple of 2000
  --core CPU               CPU used by the tuned run; default first allowed CPU
  --realtime-priority N    SCHED_FIFO priority in [1, 99]; default 20
  --build-dir DIR          CMake build directory
  --output-dir DIR         report output directory, default bridge/results
  --no-build               use an existing telemetry_latency_baseline binary
  --help                   show this help
EOF
}

while (($# > 0)); do
  case "$1" in
    --orders)
      ORDERS=$2
      shift 2
      ;;
    --core)
      CORE=$2
      shift 2
      ;;
    --realtime-priority)
      REALTIME_PRIORITY=$2
      shift 2
      ;;
    --build-dir)
      BUILD_DIR=$2
      shift 2
      ;;
    --output-dir)
      OUTPUT_DIR=$2
      shift 2
      ;;
    --no-build)
      AUTO_BUILD=0
      shift
      ;;
    --help|-h)
      usage
      exit 0
      ;;
    *)
      echo "unknown argument: $1" >&2
      exit 2
      ;;
  esac
done

die() {
  echo "ERROR: $*" >&2
  exit 1
}

if [[ ! "$ORDERS" =~ ^[0-9]+$ ]] ||
    ((ORDERS < 2000 || ORDERS % 2000 != 0)); then
  die "--orders must be a positive multiple of 2000"
fi
if [[ ! "$REALTIME_PRIORITY" =~ ^[0-9]+$ ]] ||
    ((REALTIME_PRIORITY < 1 || REALTIME_PRIORITY > 99)); then
  die "--realtime-priority must be in [1, 99]"
fi

if [[ -z "$CORE" ]]; then
  allowed_list=$(awk '/^Cpus_allowed_list:/ {print $2}' /proc/self/status)
  [[ -n "$allowed_list" ]] || die "cannot determine allowed CPU list"
  CORE=${allowed_list%%,*}
  CORE=${CORE%%-*}
fi
if [[ ! "$CORE" =~ ^[0-9]+$ ]]; then
  die "--core must be a non-negative integer"
fi

BINARY=${TELEMETRY_BASELINE_BIN:-"$BUILD_DIR/telemetry/telemetry_latency_baseline"}
if [[ "$AUTO_BUILD" == "1" ]]; then
  cmake -S "$ENGINE_ROOT" -B "$BUILD_DIR" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DBUILD_TELEMETRY=ON \
    -DBUILD_TESTING=OFF
  cmake --build "$BUILD_DIR" --target telemetry_latency_baseline
fi
[[ -x "$BINARY" ]] || die "baseline binary is not executable: $BINARY"

mkdir -p "$OUTPUT_DIR"
DEFAULT_CSV="$OUTPUT_DIR/phase1-latency-default.csv"
TUNED_CSV="$OUTPUT_DIR/phase1-latency-tuned.csv"
COMBINED_CSV="$OUTPUT_DIR/phase1-latency-baseline.csv"
REPORT="$OUTPUT_DIR/phase1-latency-baseline.md"
LOG_FILE="$OUTPUT_DIR/phase1-latency-baseline.log"
: >"$LOG_FILE"

"$BINARY" --mode default --orders "$ORDERS" \
  >"$DEFAULT_CSV" 2>>"$LOG_FILE" ||
  die "default baseline run failed; see $LOG_FILE"
"$BINARY" --mode tuned --orders "$ORDERS" --core "$CORE" \
  --realtime-priority "$REALTIME_PRIORITY" \
  >"$TUNED_CSV" 2>>"$LOG_FILE" ||
  die "tuned baseline run failed; see $LOG_FILE"

{
  head -n 1 "$DEFAULT_CSV"
  sed -n '2p' "$DEFAULT_CSV"
  sed -n '2p' "$TUNED_CSV"
} >"$COMBINED_CSV"

IFS=, read -r d_mode d_orders d_p50 d_p90 d_p99 d_p999 d_p9999 d_max \
  d_cps d_core d_pinned d_locked d_realtime d_elapsed \
  < <(sed -n '2p' "$DEFAULT_CSV")
IFS=, read -r t_mode t_orders t_p50 t_p90 t_p99 t_p999 t_p9999 t_max \
  t_cps t_core t_pinned t_locked t_realtime t_elapsed \
  < <(sed -n '2p' "$TUNED_CSV")

[[ "$d_orders" == "$ORDERS" && "$t_orders" == "$ORDERS" ]] ||
  die "baseline sample count mismatch"
[[ "$d_pinned" == "0" && "$d_locked" == "0" ]] ||
  die "default run unexpectedly applied tuning"
[[ "$t_pinned" == "1" && "$t_locked" == "1" ]] ||
  die "tuned run did not apply affinity and memory locking"

latency_reduction() {
  awk -v before="$1" -v after="$2" \
    'BEGIN { if (before == 0) print "0.00"; else printf "%.2f", (before - after) * 100 / before }'
}

throughput_change() {
  awk -v before="$1" -v after="$2" \
    'BEGIN { if (before == 0) print "0.00"; else printf "%.2f", (after - before) * 100 / before }'
}

p50_change=$(latency_reduction "$d_p50" "$t_p50")
p90_change=$(latency_reduction "$d_p90" "$t_p90")
p99_change=$(latency_reduction "$d_p99" "$t_p99")
p999_change=$(latency_reduction "$d_p999" "$t_p999")
p9999_change=$(latency_reduction "$d_p9999" "$t_p9999")
throughput_delta=$(throughput_change "$d_cps" "$t_cps")

if [[ "$t_realtime" == "1" ]]; then
  realtime_summary="已启用 SCHED_FIFO 优先级 $REALTIME_PRIORITY"
else
  realtime_summary="权限不足，已降级为默认调度"
fi

cpu_model=$(lscpu | awk -F: '/Model name/ {sub(/^[ \t]+/, "", $2); print $2; exit}')
allowed_cpus=$(awk '/^Cpus_allowed_list:/ {print $2}' /proc/self/status)
run_time=$(date -u +"%Y-%m-%dT%H:%M:%SZ")
kernel=$(uname -sr)
memlock_limit=$(ulimit -l)

cat >"$REPORT" <<EOF
# Phase 1 / F1.3 尾延迟基线

生成时间：\`$run_time\`

## 运行环境

- 内核：\`$kernel\`
- CPU：$cpu_model
- 进程允许 CPU：\`$allowed_cpus\`
- 调优模式绑定 CPU：\`$CORE\`
- 实时调度：$realtime_summary
- \`RLIMIT_MEMLOCK\`：$memlock_limit KB

## 工作负载

- MatchCore 纯撮合同价订单流，共 $ORDERS 笔指令；
- 每个周期挂入 1000 笔买单，再用 1000 笔卖单撮合清空；
- 正式测量前预热 20000 笔，正式运行结束时盘口为空；
- 单笔延迟包含一次 \`OrderBook::Process\` 和前后两次 \`NowNs()\` 读取；
- 命令生成、预热和报告输出不进入单笔延迟统计。

## Before/After 对比

| 模式 | 样本数 | P50 ns | P90 ns | P99 ns | P99.9 ns | P99.99 ns | Max ns | 指令/秒 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Before：默认调度 | $d_orders | $d_p50 | $d_p90 | $d_p99 | $d_p999 | $d_p9999 | $d_max | $d_cps |
| After：绑核 + 锁页 | $t_orders | $t_p50 | $t_p90 | $t_p99 | $t_p999 | $t_p9999 | $t_max | $t_cps |

相对默认调度，After 模式的分位数变化如下（正数表示耗时降低）：

| P50 | P90 | P99 | P99.9 | P99.99 |
| ---: | ---: | ---: | ---: | ---: |
| $p50_change% | $p90_change% | $p99_change% | $p999_change% | $p9999_change% |

吞吐量变化：\`$throughput_delta%\`（正数表示提升）。

## 基线用途

本报告记录 Phase 2 热路径优化前的 MatchCore 撮合段 Before 基线。后续修改
撮合路径时，应使用相同工作量、CPU 和系统权限重新运行本脚本并对比 P50 至
P99.99；RiskGate、OMS 和 FeedHub 的跨模块联调结果应另记入各自基准。

原始结果：

- \`phase1-latency-baseline.csv\`
- \`phase1-latency-default.csv\`
- \`phase1-latency-tuned.csv\`
- \`phase1-latency-baseline.log\`
EOF

echo "baseline report: $REPORT"
echo "baseline csv:    $COMBINED_CSV"
