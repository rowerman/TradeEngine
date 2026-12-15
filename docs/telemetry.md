# telemetry

`telemetry` 提供订单全链路低开销时间戳采集、尾延迟直方图、线程调度调优和
基线报告导出，不负责 HTTP 指标服务。

## 职责

- `NowNs()` 通过 `CLOCK_MONOTONIC_RAW` 返回不受时间墙钟调整影响的纳秒值。
- `CalibrateTsc()` 在 x86 环境校准 TSC 到纳秒的换算参数。
- `RecordStage()` 将时间戳写入 `TraceAndOrderMeta` 的入口、风控、撮合或出盘字段。
- `LatencyTracker` 保存一份校准结果，供同一运行链路复用。
- `HdrHistogram` 以固定对数桶统计延迟分位数、最大值并导出 Markdown/CSV。
- `LatencyHistogramSet` 统一统计 `T_risk`、`T_match`、`T_e2e`。
- `PinCurrentThread()`、`LockProcessMemory()` 和 `SetRealtimePriority()` 提供
  Linux 线程绑核、进程锁页和实时调度设置。

## 接口

默认打点直接使用系统单调时钟：

```cpp
telemetry::RecordStage(meta, telemetry::Stage::kRisk);
```

需要确定性测试或显式选择 TSC 时，可先校准并复用一个跟踪器：

```cpp
const auto calibration = telemetry::CalibrateTsc();
telemetry::LatencyTracker tracker{*calibration};
tracker.RecordStage(meta, telemetry::Stage::kMatch);
```

阶段与元数据字段的对应关系固定为：

| `Stage` | `TraceAndOrderMeta` 字段 |
| --- | --- |
| `kIngress` | `ts_ingress_ns` |
| `kRisk` | `ts_risk_ns` |
| `kMatch` | `ts_match_ns` |
| `kEgress` | `ts_egress_ns` |

## 延迟统计

`HdrHistogram` 在构造时一次性分配 7424 个桶。0–255ns 使用精确桶；更高值按
2 倍频区间划分，每区间 128 个线性子桶。`RecordValue()` 仅执行位运算和计数，
不分配内存；高位值的桶内代表值相对误差低于 1%。

`ValueAtPercentile()` 使用 `[0, 100]` 分位点，返回最近秩样本所在桶的代表值；
0 和 100 分别返回精确最小值和最大值。`Merge()` 可合并分布在多个线程或进程
中的结果，不做跨对象同步。

使用阶段元数据记录三组延迟：

```cpp
telemetry::LatencyHistogramSet histograms;
histograms.Record(meta);
histograms.DumpReport(std::cout);  // Markdown
histograms.DumpCsv(std::cout);     // CSV
```

三组指标固定为：

| 指标 | 计算方式 |
| --- | --- |
| `T_risk` | `ts_risk_ns - ts_ingress_ns` |
| `T_match` | `ts_match_ns - ts_risk_ns` |
| `T_e2e` | `ts_egress_ns - ts_ingress_ns` |

缺失或逆序的阶段时间戳不会被写入。报告统一输出 Count、P50、P90、P99、
P99.9、P99.99 和 Max，多行结果可直接比较。

## 时钟模式

默认路径使用 `CLOCK_MONOTONIC_RAW`。构建时传入
`-DTELEMETRY_ENABLE_RDTSC=ON` 后，默认构造函数和双参数 `RecordStage()` 使用
TSC；校准不可用时仍退回系统单调时钟。

TSC 换算是无除法的 128 位定点乘法。该模式要求运行平台的 TSC 稳定且各 CPU
同步，生产启用时应在启动阶段创建 `LatencyTracker` 完成校准，并结合绑核使用；
否则保持默认系统单调时钟模式。

## 线程调优

```cpp
telemetry::PinCurrentThread(core_id, &log);
telemetry::LockProcessMemory(&log);
if (!telemetry::SetRealtimePriority(20, &log)) {
  // 日志已记录权限错误，继续使用默认调度。
}
```

`PinCurrentThread()` 使用 `pthread_setaffinity_np`；`LockProcessMemory()` 使用
`mlockall(MCL_CURRENT | MCL_FUTURE)`；`SetRealtimePriority()` 使用
`SCHED_FIFO`。未传日志对象时写入 `stderr`。前两项失败应视为基线配置未生效，
实时优先级权限不足则允许降级并继续运行。

## 性能基线

```bash
./bridge/scripts/run_latency_baseline.sh
```

脚本以 Release 构建 `telemetry_latency_baseline`，运行默认调度和绑核锁页两组
各 50 万笔 MatchCore 合成订单，输出：

- `bridge/results/phase1-latency-baseline.md`；
- `bridge/results/phase1-latency-baseline.csv`；
- Default、Tuned 原始 CSV 和运行日志。

可通过 `--orders`、`--core`、`--realtime-priority`、`--build-dir` 和
`--output-dir` 覆盖默认参数。脚本测量的是 MatchCore 撮合段，不替代
RiskGate、OMS、FeedHub 的跨模块联调基准。

## 依赖关系

- 依赖 `trading_common::trading_common` 的 `TraceAndOrderMeta` 契约。
- 不被其他业务模块反向依赖，业务模块按阶段调用其公开接口。
- 线程调优接口依赖 pthread 与 Linux 调度、锁页系统调用。
- `telemetry_latency_baseline` 仅在顶层工程已提供 `matchcore::matchcore` 时构建。
- 单元测试使用 GTest；运行库不依赖第三方库，热路径不分配内存或加锁。

## 修改约束

- 打点只写本阶段字段，不得覆盖定序、任期或业务字段。
- 热路径不得加入堆分配、锁、日志输出或系统墙钟调用。
- TSC 参数变化必须同步检查乘除精度、溢出饱和和无效校准回退测试。
- 新增阶段时需同步公共元数据布局和全部调用方，不能直接复用保留字段。
- 直方图桶布局变更必须同步更新误差分析、完整 `uint64_t` 边界和合并测试。
- `HdrHistogram` 和 `LatencyHistogramSet` 不做跨线程写入同步，并发记录应分对象
  进行，结束后再调用 `Merge()`。
- 调用 `LockProcessMemory()` 前应完成或触达需要常驻内存的分配，避免后续缺页
  受锁页上限影响。
- 基线报告必须保留真实的 CPU、锁页、实时调度降级状态及原始 CSV。
