# Telemetry 全链路观测接入逐特性开发与验收清单（Feature Record）

本清单将 `telemetry` 模块接入交易核心引擎（`TradeBridge`、`OmsLedger`、`PretradeRisk`、`MatchEngine`、`FeedHub`）与分布式 Raft 存储底座（`RaftKV`、`RaftPD`、`RaftProxy`）的工作拆分为 **5 个阶段（Phase 0 + 4 个实施批次）、12 个可独立编码与验收的 Feature**。每个批次严格控制修改边界，保证默认关闭观测时对既有构建与热路径零侵入。

## Phase 0：`telemetry` 跨标准分层与指标契约扩展

### \[x\] F0.1 拆分 C++17 兼容的 `telemetry_core` 与 C++20 `telemetry` 构建目标

* **目标**：解决 `RaftKV` / `RaftPD`（C++17）无法直接链接 `telemetry::telemetry`（C++20 + `trading_common`）的构建障碍，将不依赖 `TraceAndOrderMeta` 的能力下沉为 `telemetry_core` 静态库。

* **文件位置**：`telemetry/CMakeLists.txt`、`telemetry/src/hdr_histogram.cc`（如需拆分 `LatencyHistogramSet` 到独立源文件）

* **目标划分**：
  * `telemetry::core`（`cxx_std_17`）：`clock.cc`、`thread_affinity.cc`、`metrics_registry.cc`、`metrics_http_server.cc`、`hdr_histogram.cc`（基础 `HdrHistogram`）。
  * `telemetry::telemetry`（`cxx_std_20`，依赖 `telemetry::core` + `trading_common::trading_common`）：`latency_tracker.cc` 及 `LatencyHistogramSet::Record(const TraceAndOrderMeta&)`。

* **测试验收**：原有 `telemetry` 全部单测 100% 通过；新增 C++17 编译检查确认 `telemetry::core` 不传递 C++20 标志或 `trading_common` 依赖。

### \[x\] F0.2 扩展 `MetricsRegistry` 枚举与 Raft/存储延迟指标族

* **目标**：在保持原有 4 模块（`oms`/`riskgate`/`matchcore`/`feedhub`）和 3 延迟（`risk`/`match`/`e2e`）指标名称与语义不变的前提下，补充 Raft 存储底座所需模块与延迟指标。

* **文件位置**：`telemetry/include/telemetry/metrics_registry.h`、`telemetry/src/metrics_registry.cc`、`telemetry/tests/metrics_registry_test.cc`、`docs/telemetry.md`

* **必写扩展**：
  * `MetricsModule` 新增 `kRaftKv` (`raftkv`)、`kRaftPd` (`raftpd`)、`kRaftProxy` (`raftproxy`)。
  * `MetricsLatency` 新增 `kRaftCommit` (`raft_commit`)、`kRaftApply` (`raft_apply`)、`kStorageTxn` (`storage_txn`)。

* **测试验收**：覆盖新增枚举的计数、水位、背压、滑窗 P99 与 Prometheus 文本格式导出单测，非法枚举越界防护保持有效。

## Phase 1（批次 1）：交易核心引擎四阶段打点与指标埋点

### \[x\] F1.1 `TradingRuntime` 注入可选 `LatencyTracker`、`MetricsRegistry` 与 `LatencyHistogramSet`

* **目标**：在 `bridge` 顶层接入 `telemetry::telemetry` 依赖（受 `TRADEBRIDGE_ENABLE_TELEMETRY` / `BUILD_TELEMETRY` 控制），在 `TradingRuntimeOptions` 中提供可选观测配置，不破坏现有构造函数调用方。

* **文件位置**：`bridge/CMakeLists.txt`、`bridge/include/tradebridge/runtime/trading_runtime.h`、`bridge/src/runtime/trading_runtime.cc`

* **必写接口**：`TelemetryRuntimeOptions`（`metrics`、`enable_latency_tracking`、`use_rdtsc`）、`TradingRuntime::ExportLatencyReport(std::ostream&)`（或快照返回）。

* **测试验收**：`BUILD_TELEMETRY=OFF` 与 `BUILD_TELEMETRY=ON` 两种配置下全量 `bridge` 构建及现有单测 100% 通过。

### \[x\] F1.2 `OmsLedger` 与 `TradingRuntime::Submit` 入口/出盘打点与指标上报

* **目标**：在订单进入交易运行时处记录 `Stage::kIngress` 时间戳与 `kOms` 提交/队列水位/背压，在回报完成处记录 `Stage::kEgress` 时间戳、计算 `T_e2e` 并写入 `LatencyHistogramSet` 与 `MetricsRegistry`。

* **文件位置**：`bridge/src/runtime/trading_runtime.cc`、`OmsLedger/include/omsledger/coro/report_dispatcher.h`

* **测试验收**：单测提交多笔订单后验证 `meta.ts_ingress_ns > 0`、`meta.ts_egress_ns >= meta.ts_ingress_ns`，`kOms` 事件计数与提交数严格一致。

### \[x\] F1.3 `PretradeRisk`、`MatchEngine` 与 `FeedHub` 可选埋点接入

* **目标**：在风控、撮合、行情分发路径以可空指针方式接入打点器与指标表，消除模块间反向强耦合。

* **文件位置**：`PretradeRisk/include/riskgate/account/risk_shard.h`、`MatchEngine/include/matchcore/engine/sequencer.h`、`MatchEngine/include/matchcore/engine/matching_shard.h`、`bridge/src/runtime/feed_bridge.cc`

* **采集内容**：
  * `RiskGate`：写入 `Stage::kRisk`，调用 `RecordRiskDecision(accepted)`、记录 `kRisk` 延迟与 `kRiskGate` 背压。
  * `MatchCore`：写入 `Stage::kMatch`，记录 `kMatch` 延迟、`kMatchCore` 事件数、队列水位与背压。
  * `FeedHub`：记录 `kFeedHub` 事件数、队列水位与背压/gap。

* **测试验收**：集成测试下验证 `T_risk`、`T_match`、`T_e2e` 均存在有效样本，风控拒单计数与实际拒单数精确相等；TSan 零竞态。

## Phase 2（批次 2）：线程调度调优与 `TradeCore` Prometheus 服务装配

### \[x\] F2.1 `TradingRuntime` 启动期可选绑核、锁页与 RT 优先级调优

* **目标**：将 `PinCurrentThread`、`LockProcessMemory`、`SetRealtimePriority` 接入运行时工作线程启动流程；无权限时记录降级日志而不阻断启动。

* **文件位置**：`bridge/include/tradebridge/runtime/trading_runtime.h`、`bridge/src/runtime/trading_runtime.cc`

* **测试验收**：单测验证关闭时零系统调用变化；开启并传入合法核心号时线程绑核生效，无 RT 权限时优雅降级继续运行。

### \[x\] F2.2 `full_cluster_main.cc` 装配 `MetricsHttpServer` 与 CLI 开关

* **目标**：在 `tradebridge_cluster` / `tradecore_server` 中增加 `--metrics-bind`、`--metrics-port`（0 表示禁用，推荐默认 `9100` 按需启用）、`--metrics-nice`、`--enable-telemetry`、`--enable-rdtsc` 等参数，统一管理 `MetricsHttpServer` 启停生命周期。

* **文件位置**：`bridge/src/app/full_cluster_main.cc`

* **测试验收**：启动 `tradecore_server` 后通过 `curl http://127.0.0.1:9100/metrics` 抓取到实时刷新的 `tradeengine_*` 指标，优雅停机时服务线程安全回收。

## Phase 3（批次 3）：Raft 存储底座接入 `telemetry_core`

### \[x\] F3.1 `RaftKV` 接入 `telemetry_core` 与独立 `/metrics` 暴露

* **目标**：在 `RaftKV` 中增加可选 `RAFTKV_ENABLE_TELEMETRY` 开关并链接 `telemetry::core`，采集 Raft 提交/应用延迟、事件吞吐、队列水位及背压，在 `raftkv_server` 暴露独立 `/metrics` 端口（如 `9101`）。

* **文件位置**：`RaftKV/CMakeLists.txt`、`RaftKV/src/raft/raft_node.cc`、`RaftKV/src/server/kv_state_machine.cc`、`RaftKV/src/server/kv_server.cc`、`RaftKV/src/server/main.cc`

* **测试验收**：`RaftKV` 开关关闭/开启均编译通过，启动单节点或集群后 `curl :9101/metrics` 可看到 `kRaftKv` 事件与 `kRaftCommit`/`kRaftApply` P99 样本。

### \[x\] F3.2 `RaftPD` 接入 `telemetry_core` 与独立 `/metrics` 暴露

* **目标**：在 `RaftPD` 中增加可选 `RAFTPD_ENABLE_TELEMETRY` 开关，采集 `TsoAllocator` 与 `LeaseManager` 请求计数、异常背压及服务吞吐，在 `raftpd_server` 暴露独立 `/metrics` 端口（如 `9102`）。

* **文件位置**：`RaftPD/CMakeLists.txt`、`RaftPD/src/tso/tso_allocator.cc`、`RaftPD/src/tso/lease_manager.cc`、`RaftPD/src/server/pd_server.cc`、`RaftPD/src/server/main.cc`

* **测试验收**：`RaftPD` 开关关闭/开启均编译通过，抓取 `:9102/metrics` 可见 `kRaftPd` 实时指标。

### \[x\] F3.3 `RaftProxy` 接入 `telemetry_core` 与独立 `/metrics` 暴露

* **目标**：在 `RaftProxy` 中增加可选 `RAFTPROXY_ENABLE_TELEMETRY` 开关，采集 `TxnCoordinator` 事务延迟（`kStorageTxn`）、提交/中止计数与 `KvBackendClient` 熔断/背压，在 `raftproxy` 暴露独立 `/metrics` 端口（如 `9103`）。

* **文件位置**：`RaftProxy/CMakeLists.txt`、`RaftProxy/src/txn/txn_coordinator.cc`、`RaftProxy/src/storage_client/kv_backend_client.cc`、`RaftProxy/src/server/proxy_server.cc`、`RaftProxy/src/server/main.cc`

* **测试验收**：`RaftProxy` 开关关闭/开启均编译通过，抓取 `:9103/metrics` 可见 `kRaftProxy` 与 `kStorageTxn` 实时指标。

## Phase 4（批次 4）：端到端观测验证与性能回归

### \[x\] F4.1 全链路（核心引擎 + Raft 三件套）Prometheus 抓取集成测试

* **目标**：拉起带 telemetry 的 `RaftKV` + `RaftPD` + `RaftProxy` + `tradecore_server`，回放/提交合成订单后并发抓取全部 4 个 `/metrics` 端点并校验关键指标单调递增与非零延迟样本。

* **文件位置**：`bridge/tests/telemetry_integration_test.cc`

* **测试验收**：4 个端点全部返回 200 及合法 Prometheus 0.0.4 格式文本；`oms`、`riskgate`、`matchcore`、`feedhub`、`raftkv`、`raftpd`、`raftproxy` 七类标签均存在有效数据。

### \[x\] F4.2 观测开销与抓取抖动对比回归报告

* **目标**：对比“关闭 telemetry” vs “开启打点 + 并发 `curl /metrics`”两组压测的 `P50 / P99 / P99.9 / P99.99`，确认接入监控后未引入显著尾延迟退化。

* **文件位置**：`bridge/results/telemetry_integration_report.md`

* **测试验收**：留存真实压测数据报告，确认 ASan/TSan 零新增告警且未开启开关时性能零回归。
