# Telemetry 全链路观测接入架构技术设计文档（Telemetry Integration）

## 1. 现状核查与设计目标

经代码库核查，`telemetry` 模块**确实尚未接入**交易核心引擎（`MatchEngine`、`PretradeRisk`、`OmsLedger`、`FeedHub`、`TradeBridge`）与分布式 Raft 存储底座（`RaftKV`、`RaftPD`、`RaftProxy`）：

- 根目录 [CMakeLists.txt](file:///home/hanwen/C++/TradeEngine/CMakeLists.txt) 与 [CMakePresets.json](file:///home/hanwen/C++/TradeEngine/CMakePresets.json) 中 `BUILD_TELEMETRY` 默认均为 `OFF`。
- 除 `telemetry/` 目录自身及离线基线工具 `telemetry/tools/latency_baseline_benchmark.cc`（由 [run_latency_baseline.sh](file:///home/hanwen/C++/TradeEngine/bridge/scripts/run_latency_baseline.sh) 调用）外，核心引擎与 Raft 目录下**没有任何源码** `#include` 过 `telemetry/` 头文件，也没有任何运行时目标链接 `telemetry::telemetry`。
- 唯一已就绪的接入前提是 `trading_common/include/trading_common/types.h` 中的 `TraceAndOrderMeta`（64B 对齐）已经预留了 `ts_ingress_ns`、`ts_risk_ns`、`ts_match_ns`、`ts_egress_ns` 四个阶段时间戳字段。

本方案的目标是在**不污染热路径性能、不破坏现有构建默认行为、不强制升级 Raft 模块 C++ 标准**的前提下，将 `telemetry` 的四大能力（阶段打点时钟、`HdrHistogram` 尾延迟统计、线程绑核与锁页、`MetricsRegistry` + `MetricsHttpServer` Prometheus 暴露）系统性地接入交易核心引擎与 Raft 存储集群。

### 1.1 核心能力清单

- **`telemetry` 跨标准分层与指标扩展（Phase 0）**：将不依赖 `trading_common` 的纯 C++17 核心目标（`telemetry_core`）与依赖 `TraceAndOrderMeta` 的打点目标（`telemetry`）拆层，消除 `RaftKV`/`RaftPD`（C++17）的接入障碍；同时扩展 `MetricsRegistry` 模块枚举与 Raft/存储延迟指标族。
- **交易核心引擎全链路接入（批次 1）**：通过可空指针注入（默认关闭、热路径零开销分支）把 `LatencyTracker`、`MetricsRegistry` 与 `LatencyHistogramSet` 接入 `TradingRuntime`、`OmsLedger`、`PretradeRisk`、`MatchEngine` 与 `FeedHub`，完成四阶段 `TraceAndOrderMeta` 时间戳闭环。
- **线程调优与进程级 Prometheus 服务装配（批次 2）**：在 `TradeBridge` 的运行时配置与 `full_cluster_main.cc` 中装配可选的 `PinCurrentThread` / `LockProcessMemory` / `SetRealtimePriority` 启动调优，以及独立低优先级（`nice=19`）`MetricsHttpServer`。
- **Raft 存储底座接入（批次 3）**：分别在 `RaftKV`、`RaftPD`、`RaftProxy` 的非热路径或轻量原子埋点处接入 `telemetry_core`，按独立端口暴露 Prometheus `/metrics`，覆盖 Raft 复制/应用延迟、LSM/WAL 状态、TSO/Lease 租约与 MVCC 事务指标。
- **端到端观测验证与回归基准（批次 4）**：通过集成测试与压测验证各进程 `/metrics` 指标实时准确、抓取期间对撮合 P99.9 延迟无显著抖动，并在关闭观测开关时保持零行为变化。

### 1.2 核心技术选型总览

| 架构层次 | 核心技术方案 | 关键设计考量 |
| :--- | :--- | :--- |
| 构建分层层 | `telemetry_core`（C++17，无 `trading_common` 依赖）+ `telemetry`（C++20，含 `LatencyTracker`/`LatencyHistogramSet`） | `RaftKV`/`RaftPD` 当前为 C++17，`RaftProxy`/交易引擎为 C++20；拆层可零侵入复用同一套 `MetricsRegistry` 与 `MetricsHttpServer` |
| 热路径接入层 | 可选指针注入（`MetricsRegistry*` / `const LatencyTracker*`）+ 单预测分支 | 未启用观测时仅一次 `ptr != nullptr` 判断；启用后仅做缓存行对齐原子加与可选 TSC 采样，零锁、零堆分配 |
| 延迟打点层 | 复用 `TraceAndOrderMeta` 四阶段时间戳 + `CLOCK_MONOTONIC_RAW` / `TELEMETRY_ENABLE_RDTSC` | 避免重复设计元数据契约；默认 `CLOCK_MONOTONIC_RAW` 安全兼容多核，绑核场景可按需开启 RDTSC |
| 离线/终态剖析层 | 分线程独立 `LatencyHistogramSet` + 停机/周期 `Merge()` | `HdrHistogram` 非线程安全，按分片或工作线程各自持有实例，杜绝跨核锁竞争 |
| 在线导出层 | 每进程独立 `MetricsHttpServer`（默认 `nice=19`、回环地址可配） | `TradeCore:9100`、`RaftKV:9101`、`RaftPD:9102`、`RaftProxy:9103`，与业务线程严格物理隔离 |

## 2. 关键架构问题与设计权衡

### 2.1 为什么不直接让 `RaftKV` / `RaftPD` 链接现有 `telemetry::telemetry`？

现有 [telemetry/CMakeLists.txt](file:///home/hanwen/C++/TradeEngine/telemetry/CMakeLists.txt) 强制声明了 `target_compile_features(telemetry PUBLIC cxx_std_20)` 并 `PUBLIC` 链接 `trading_common::trading_common`。而：
- [RaftKV/CMakeLists.txt](file:///home/hanwen/C++/TradeEngine/RaftKV/CMakeLists.txt) 与 [RaftPD/CMakeLists.txt](file:///home/hanwen/C++/TradeEngine/RaftPD/CMakeLists.txt) 均使用 `CMAKE_CXX_STANDARD 17`。
- [RaftProxy/CMakeLists.txt](file:///home/hanwen/C++/TradeEngine/RaftProxy/CMakeLists.txt) 已经使用 `CMAKE_CXX_STANDARD 20`。

实际核查 `telemetry/include/telemetry/` 下全部 6 个头文件后确认：`clock.h`、`hdr_histogram.h`、`thread_affinity.h`、`metrics_registry.h`、`metrics_http_server.h` 均**只使用 C++17 标准库**，真正依赖 C++20 `trading_common` 的只有 `latency_tracker.h` 与 `LatencyHistogramSet::Record(const TraceAndOrderMeta&)`。

**权衡结论**：不强行把 `RaftKV`、`RaftPD` 迁移到 C++20（改动范围大、易引入无关构建风险），而是在 `telemetry/CMakeLists.txt` 中拆出 `telemetry_core` 静态库（C++17，不含 `trading_common`），由 `telemetry` 链接 `telemetry_core` 并保留原有对外接口兼容。

### 2.2 为什么 `MetricsRegistry` 需要扩展而不是让 Raft 复用 `kOms` 等旧标签？

当前 [metrics_registry.h](file:///home/hanwen/C++/TradeEngine/telemetry/include/telemetry/metrics_registry.h) 中：
- `MetricsModule` 硬编码了 `kOms`、`kRiskGate`、`kMatchCore`、`kFeedHub`（`kMetricsModuleCount = 4`）。
- `MetricsLatency` 硬编码了 `kRisk`、`kMatch`、`kEndToEnd`（3 个 10s 滑窗）。

如果强行把 Raft 模块塞进原有标签，会导致监控语义混乱、Prometheus 报警规则无法区分。因此在 Phase 0 中最小化扩展枚举与标签：

| 枚举 | 现有项 | 新增项 |
| :--- | :--- | :--- |
| `MetricsModule` | `kOms` (`oms`), `kRiskGate` (`riskgate`), `kMatchCore` (`matchcore`), `kFeedHub` (`feedhub`) | `kRaftKv` (`raftkv`), `kRaftPd` (`raftpd`), `kRaftProxy` (`raftproxy`) |
| `MetricsLatency` | `kRisk` (`risk`), `kMatch` (`match`), `kEndToEnd` (`e2e`) | `kRaftCommit` (`raft_commit`), `kRaftApply` (`raft_apply`), `kStorageTxn` (`storage_txn`) |

同时保留原有 8 个 Prometheus 指标名称和标签完全不变，确保旧测试与文档向后兼容；对风控拒单率等专属指标，仅在对应计数 > 0 时按原语义输出。

### 2.3 观测开销控制：如何防止监控拖慢热路径？

1. **编译期 + 运行期双开关**：
   - `bridge/CMakeLists.txt` 新增 `TRADEBRIDGE_ENABLE_TELEMETRY`（当顶层 `BUILD_TELEMETRY=ON` 时自动开启或允许显式开关）；
   - `RaftKV` / `RaftPD` / `RaftProxy` 各自新增 `*_ENABLE_TELEMETRY`（默认 `OFF`）；
   - 运行时 `TradingRuntimeOptions` 新增 `TelemetryRuntimeOptions`，默认 `metrics = nullptr`、`enable_latency_tracking = false`，不改变既有单测行为。
2. **打点零锁零分配**：热路径只调用 `LatencyTracker::RecordStage` 与 `MetricsRegistry::Record*`，不构造 `std::string`、不写日志、不持锁。
3. **直方图分线程收集**：`LatencyHistogramSet` 由 `TradingRuntime` 的回报处理/汇总端集中消费或按分片独立持有，避免多线程竞争写同一组桶数组。
4. **低优先级 HTTP 导出**：`MetricsHttpServer` 默认 `nice_value = 19` 绑定独立线程，默认监听 `127.0.0.1`，不抢占撮合/风控绑核 CPU。

### 2.4 各批次依赖关系

| 批次 | 核心交付 | 硬前置依赖 | 解耦说明 |
| :--- | :--- | :--- | :--- |
| **Phase 0** | `telemetry_core` 分层（C++17）+ `MetricsRegistry` 枚举扩展 | 无 | 后续所有模块接入的公共底座 |
| **批次 1** | 交易核心引擎四阶段打点与 `MetricsRegistry` 埋点 | Phase 0 | 仅修改 `bridge` 与各核心模块可选注入点 |
| **批次 2** | 线程调优（绑核/锁页/RT 降级）与 `TradeCore` `MetricsHttpServer` 装配 | 批次 1 | 与批次 3 **完全正交，可并行推进** |
| **批次 3** | `RaftKV` / `RaftPD` / `RaftProxy` 接入 `telemetry_core` 与独立 `/metrics` | Phase 0 | 与批次 1/2 **完全正交，可并行推进** |
| **批次 4** | 全链路联调、抓取抖动压测与回归报告留档 | 批次 2 + 批次 3 | 验收阶段 |

## 3. 整体接入拓扑与关键埋点设计

### 3.1 多进程监控拓扑

```text
+-----------------------------------------------------------------------+
|                       Prometheus / curl 抓取层                         |
+-----------------------------------------------------------------------+
     | :9100/metrics       | :9101/metrics       | :9102/metrics       | :9103/metrics
     v                     v                     v                     v
+----------------+   +----------------+   +----------------+   +----------------+
| TradeCore      |   | RaftKV         |   | RaftPD         |   | RaftProxy      |
| (full_cluster) |   | (raftkv_server)|   | (raftpd_server)|   | (raftproxy)    |
|                |   |                |   |                |   |                |
| MetricsServer  |   | MetricsServer  |   | MetricsServer  |   | MetricsServer  |
|   (nice=19)    |   |   (nice=19)    |   |   (nice=19)    |   |   (nice=19)    |
|      ^         |   |      ^         |   |      ^         |   |      ^         |
| MetricsRegistry|   | MetricsRegistry|   | MetricsRegistry|   | MetricsRegistry|
+----------------+   +----------------+   +----------------+   +----------------+
  ^   ^   ^   ^             ^                     ^                     ^
  |   |   |   |             |                     |                     |
 OMS Risk Match Feed   RaftNode/KV/WAL       TSO/Lease/PD       TxnCoordinator/RPC
  \   |   |   /
 TraceAndOrderMeta (4 stage timestamps)
  -> LatencyHistogramSet (T_risk, T_match, T_e2e)
```

### 3.2 交易核心引擎四阶段打点与指标埋点

| 阶段 / 模块 | 代码落位 | 采集动作 |
| :--- | :--- | :--- |
| `Stage::kIngress` / `kOms` | `bridge/src/runtime/trading_runtime.cc`（`TradingRuntime::Submit` 入口） | 写入 `meta.ts_ingress_ns`；更新 `kOms` 队列水位、背压与提交计数 |
| `Stage::kRisk` / `kRiskGate` | `PretradeRisk`（`RiskShard` 完成风控决策处） | 写入 `meta.ts_risk_ns`；调用 `RecordRiskDecision(accepted)`、`RecordEvent(kRiskGate)`、记录 `MetricsLatency::kRisk` |
| `Stage::kMatch` / `kMatchCore` | `MatchEngine`（`Sequencer` / `MatchingShard` 输出成交或挂单事件处） | 写入 `meta.ts_match_ns`；更新 `kMatchCore` 队列水位/背压、`RecordEvent(kMatchCore)`、记录 `MetricsLatency::kMatch` |
| `Stage::kEgress` / `kOms` | `TradingRuntime` 回报分发与 `promise` 完成路径 | 写入 `meta.ts_egress_ns`；记录 `MetricsLatency::kEndToEnd` 并写入 `LatencyHistogramSet::Record(meta)` |
| `kFeedHub` | `bridge/src/runtime/feed_bridge.cc`（帧发布与消费处） | 调用 `RecordEvent(kFeedHub)`、更新队列水位及背压/gap/overrun 对应计数 |

### 3.3 Raft 存储底座指标埋点

| 模块 | 代码落位 | 采集动作 |
| :--- | :--- | :--- |
| `RaftKV` | `RaftNode`（日志提交）、`KvStateMachine`（apply）、`KvServer`（请求处理） | `RecordEvent(kRaftKv)`；记录 `kRaftCommit`、`kRaftApply` 延迟；更新待 apply 队列深度与背压 |
| `RaftPD` | `PdServer`、`TsoAllocator`、`LeaseManager` | `RecordEvent(kRaftPd)`；记录 TSO 分配、Lease 申请/续约请求数及异常背压 |
| `RaftProxy` | `ProxyServer`、`TxnCoordinator`、`KvBackendClient` | `RecordEvent(kRaftProxy)`；记录 `kStorageTxn` 端到端 MVCC 事务延迟及后端 RPC 熔断/背压 |

## 4. 目录与接口改动规划

```text
TradeEngine/
├── telemetry/
│   ├── CMakeLists.txt                   # [Phase 0] 拆分 telemetry_core (C++17) 与 telemetry (C++20)
│   ├── include/telemetry/
│   │   ├── metrics_registry.h           # [Phase 0] 扩展 kRaftKv/kRaftPd/kRaftProxy 与 Raft 延迟指标
│   │   └── ...
│   └── src/metrics_registry.cc          # [Phase 0] 同步枚举索引与 Prometheus 标签映射
├── bridge/
│   ├── CMakeLists.txt                   # [批次 1] 增加 TRADEBRIDGE_ENABLE_TELEMETRY 开关并链接 telemetry::telemetry
│   ├── include/tradebridge/runtime/
│   │   └── trading_runtime.h            # [批次 1/2] 新增 TelemetryRuntimeOptions 与直方图快照导出接口
│   ├── src/runtime/
│   │   ├── trading_runtime.cc           # [批次 1/2] 注入 LatencyTracker/MetricsRegistry/线程调优
│   │   └── feed_bridge.cc               # [批次 1] FeedHub 指标埋点
│   └── src/app/full_cluster_main.cc     # [批次 2] CLI 参数 (--metrics-port/--pin-cores/--mlock) 与 MetricsHttpServer
├── PretradeRisk/                        # [批次 1] RiskShard 可选注入 MetricsRegistry / LatencyTracker
├── MatchEngine/                         # [批次 1] Sequencer/MatchingShard 可选注入 MetricsRegistry / LatencyTracker
├── OmsLedger/                           # [批次 1] ReportDispatcher/Pipeline 可选指标上报
├── RaftKV/                              # [批次 3] CMake 接入 telemetry_core + Raft/KV 埋点 + 独立 /metrics
├── RaftPD/                              # [批次 3] CMake 接入 telemetry_core + TSO/Lease 埋点 + 独立 /metrics
└── RaftProxy/                           # [批次 3] CMake 接入 telemetry_core + Txn 埋点 + 独立 /metrics
```

## 5. 分阶段路线图与验收标准

| 阶段 | 里程碑名称 | 核心交付物 | 阶段验收标准 |
| :--- | :--- | :--- | :--- |
| **M0** | `telemetry` 分层与指标扩展 | `telemetry_core`（C++17）、扩展后的 `MetricsRegistry` | `telemetry` 单测全过；独立 C++17 消费示例可正常编译链接 |
| **M1** | 交易核心引擎埋点接入 | 四阶段 `TraceAndOrderMeta` 打点 + `MetricsRegistry` 注入 | `BUILD_TELEMETRY=ON/OFF` 均构建通过；单笔全链路可算出有效非负 `T_risk`/`T_match`/`T_e2e` |
| **M2** | 线程调优与 `TradeCore` HTTP 服务 | `TelemetryRuntimeOptions`、`full_cluster_main.cc` 装配 | `curl :9100/metrics` 实时刷新；未启用开关时行为与基线 100% 一致 |
| **M3** | Raft 存储底座接入 | `RaftKV`/`RaftPD`/`RaftProxy` 埋点与 `/metrics` 端口 | 三进程均可独立抓取到 Raft/TSO/Txn 实时指标 |
| **M4** | 全链路联调与抖动压测 | 端到端集成测试 + 抓取开销对比报告 | 高频压测下并发抓取 `/metrics` 对撮合 P99.9 无显著抖动，ASan/TSan 零新增告警 |
