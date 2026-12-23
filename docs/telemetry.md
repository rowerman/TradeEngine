# telemetry

`telemetry` 提供订单全链路低开销时间戳采集、尾延迟直方图、线程调度调优、
基线报告导出和旁路 Prometheus 指标暴露。

## 职责

- `NowNs()` 通过 `CLOCK_MONOTONIC_RAW` 返回不受时间墙钟调整影响的纳秒值。
- `CalibrateTsc()` 在 x86 环境校准 TSC 到纳秒的换算参数。
- `RecordStage()` 将时间戳写入 `TraceAndOrderMeta` 的入口、风控、撮合或出盘字段。
- `LatencyTracker` 保存一份校准结果，供同一运行链路复用。
- `HdrHistogram` 以固定对数桶统计延迟分位数、最大值并导出 Markdown/CSV。
- `LatencyHistogramSet` 统一统计 `T_risk`、`T_match`、`T_e2e`。
- `PinCurrentThread()`、`LockProcessMemory()` 和 `SetRealtimePriority()` 提供
  Linux 线程绑核、进程锁页和实时调度设置。
- `MetricsRegistry` 在固定槽位中汇总模块事件、队列水位、背压、风控结论和
  滑动窗口延迟 P99，记录路径只执行原子操作。
- `MetricsHttpServer` 在独立低优先级线程中响应 `GET /metrics`，将注册表当前
  快照转换为 Prometheus 文本格式。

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

## Prometheus 指标

各模块在启动时共享一份 `MetricsRegistry`，通过固定枚举写入指标：

```cpp
telemetry::MetricsRegistry metrics;

metrics.RecordEvent(telemetry::MetricsModule::kOms);
metrics.SetQueueDepth(telemetry::MetricsModule::kMatchCore, depth);
metrics.RecordBackpressure(telemetry::MetricsModule::kRiskGate);
metrics.RecordRiskDecision(false);
metrics.RecordLatency(
    telemetry::MetricsLatency::kEndToEnd, latency_ns);
```

模块状态共用的七个标签为 `oms`、`riskgate`、`matchcore`、`feedhub`、
`raftkv`、`raftpd`、`raftproxy`。延迟分为 `risk`、`match`、`e2e`、
`raft_commit`、`raft_apply`、`storage_txn` 六组，使用 10 个一秒分片保存
最近窗口的近似 P99。
分桶在低于 256ns 时精确，高位值的桶内代表值误差低于 3.2%。记录延迟时不
分配内存、不加锁，也不调用日志或网络接口。

导出的主要指标如下：

| 指标 | 类型 | 含义 |
| --- | --- | --- |
| `tradeengine_module_events_total` | counter | 各模块完成事件数 |
| `tradeengine_queue_depth` | gauge | 各模块当前队列水位 |
| `tradeengine_queue_backpressure_total` | counter | 队列满导致的背压次数 |
| `tradeengine_risk_decisions_total` | counter | 风控决策总数 |
| `tradeengine_risk_rejections_total` | counter | 风控拒绝数 |
| `tradeengine_risk_rejection_ratio` | gauge | 拒绝数除以决策总数 |
| `tradeengine_latency_p99_nanoseconds` | gauge | 当前滑窗 P99 延迟 |
| `tradeengine_latency_window_samples` | gauge | 当前滑窗样本数 |

HTTP 服务单独启动和停止，默认只监听回环地址：

```cpp
telemetry::MetricsHttpServer server{
    metrics,
    {.bind_address = "127.0.0.1",
     .port = 9100,
     .nice_value = 19}};
if (!server.Start()) {
  // 端口绑定失败，按部署策略处理。
}
// curl http://127.0.0.1:9100/metrics
server.Stop();
```

服务线程只处理 `GET /metrics`，其他路径返回 404。指标文本构造和 TCP 收发均在
该线程完成；热路径线程只读写注册表中的原子槽位。服务停止后可以重新绑定；
端口传 `0` 时由系统分配端口，实际端口通过 `BoundPort()` 获取。

性能测试连续记录事件和固定时间戳延迟，并让另一个线程持续抓取 `/metrics`。
两种原子记录的均摊开销必须保持在每次 25ns 以内；性能目标会跳过 sanitizer
构建，避免插桩开销改变结果。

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
- HTTP 指标服务依赖 pthread、POSIX socket 和 Linux 线程调度接口。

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
- 指标记录接口不得加入锁、堆分配、日志或同步网络调用。
- 延迟样本时间戳必须单调递增；回拨时间戳可能覆盖同一分片中的较新样本。
- Prometheus 抓取不得修改业务状态，新指标名称或标签变化需同步更新本文件和
  使用方看板查询。
