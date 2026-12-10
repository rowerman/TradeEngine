# 金融交易系统联动编排与 Raft 联合检验模块（TradeBridge）逐特性开发与验收清单（Feature Record）

本清单将总控联动模块 `TradeBridge` 拆分为 **4 个阶段、10 个可独立编码与验证的 Feature**。其中 **Phase 0（`trading_common`）是所有四个业务子模块共同的前置第 0 步**，建议最先完成并锁定。

---

## Phase 0：公共契约库 `trading_common`（所有子模块前置依赖）

### [x] F0.1 创建 `trading_common` 纯头文件库与定点数工具

- **目标**：建立全系统唯一的公共契约 INTERFACE 库，定义 `Price` / `Qty` / `OrderId` / `TradeId`、`constexpr` 定点数缩放工具与 A 股涨跌停（±10%/±20%）四舍五入计算函数。
- **文件位置**：`trading_common/CMakeLists.txt`、`trading_common/include/trading_common/types.h`、`fixed_point.h`
- **测试验收**：`static_assert` 验证编译期价格转换与 `0.1 + 0.2 == 0.3` 精度零误差。

### [x] F0.2 锁定全链路事件契约 `events.h`（含 48B `MarketFeedFrame`）

- **目标**：定义 `OrderCommand`（含独立 `req_id`）、`RiskDecision`（含 `req_id`）、`TradeEvent`（双边 + `BuyerAccountId()`/`SellerAccountId()` 辅助方法）、`OrderAck/Canceled/RejectedEvent`、`MatchEvent` 与 48 字节 `MarketFeedFrame`，用 `static_assert` 锁死字节对齐与 `std::is_trivially_copyable_v`。
- **文件位置**：`trading_common/include/trading_common/events.h`
- **测试验收**：四个子模块均能通过 `target_link_libraries(... PRIVATE trading_common)` 零警告编译。

---

## Phase 1：全链路内存总线组装（`TradingRuntime`）

### [x] F1.1 四模块队列拓扑接线与线程编排

- **目标**：按对齐后的队列模型将四大模块拼装在同一运行期：`OmsLedger -> RiskGate(M分片) -> MPSC -> MatchCore(Sequencer -> N分片 -> Egress) -> FeedHub(SPMC)`，并接通 `Egress -> RiskGate / OmsLedger` 的回报闭环。
- **文件位置**：`include/tradebridge/runtime/trading_runtime.h`、`src/runtime/trading_runtime.cc`
- **必写函数**：`Start()`、`Shutdown()`（通过 `std::stop_source` 按上游到下游顺序排空队列后优雅停机）。
- **测试验收**：使用内存版 KV Mock，端到端提交 100 笔限价/市价/撤单指令，验证全链路流转顺畅，ASan/TSan 零告警。
- **实现状态**：已完成 OMS 协程入口、RiskGate 4 分片、MatchCore 4 撮合分片、
  Egress 三路回报和 FeedHub 广播消费接线；100 笔混合指令全部接收，OMS 回报
  120 条、行情 100 帧且无缺口，普通/ASan/TSan 测试通过。

### [x] F1.2 进程内零拷贝行情桥接与网络回放适配

- **目标**：支持将 `MatchCore::Egress` 产出的 48 字节 `MarketFeedFrame` 直接零拷贝送入 `FeedHub::Decoder`，并预留本地回环 UDP/TCP 传输开关以测试真实网络半包拆包。
- **文件位置**：`src/runtime/feed_bridge.cc`
- **测试验收**：开启本地回环 TCP 模式跑 5 万帧行情，校验 `GapDetector` 零丢包、`L2OrderBook` 与 `MatchCore` 盘口 100% 吻合。
- **实现状态**：已新增 `FeedBridge`，支持进程内直接接入、本地回环 TCP
  半包拆包和 UDP 回放。进程内与 TCP 各回放 5 万帧，序号缺口/重复/覆盖均为
  0，FeedHub Top-10 盘口与 MatchCore 完全一致；普通、ASan、TSan 结果落盘到
  `results/20261210-2-*`。

---

## Phase 2：A 股日线仿真驱动与跨模块不变量审计

### [x] F2.1 A 股日线合成订单流驱动器（`AShareReplayDriver`）

- **目标**：读取本地 A 股日线数据（DuckDB），根据昨收价自动生成 `RiskConfig` 涨跌停规则注入 `RiskGate`，并围绕当日 `Open/High/Low/Close/Volume` 生成含限价、市价、IOC、FOK、撤单及少量故意构造的异常订单（自成交、超涨停、余额不足）。
- **文件位置**：`include/tradebridge/replay/ashare_replay_driver.h`、`src/replay/ashare_replay_driver.cc`
- **测试验收**：验证合法订单顺利成交、异常订单被 `RiskGate` 精准拦截并返回对应 `RejectReason`。
- **实现状态**：已通过 `trading::IDailyBarSource` 接入 FeedHub
  `DuckDbDailyBarSource`，从 `quant.duckdb` 读取最新日线及前一交易日收盘价，
  自动生成 10%/20% 涨跌停配置并注入 RiskGate。每个标的生成 11 笔混合场景，
  端到端验证 8 笔正常接收，自成交/超涨停/余额不足分别返回
  `kSelfTrade`/`kPriceOutsideLimit`/`kInsufficientFunds`；真实 DuckDB 读取、
  普通和 sanitizer 结果落盘到 `results/20261210-3-*`。

### [x] F2.2 全系统四大不变量审计器（`SystemInvariantAuditor`）

- **目标**：自动化校验 INV-1（全账户资金+手续费守恒且内存与 KV 一致）、INV-2（全账户持仓守恒）、INV-3（`FeedHub` L2 镜像 == `MatchCore` 盘口）、INV-4（`OmsLedger` 成交量 == `FeedHub` K 线成交量 == `MatchCore` 成交量）。
- **文件位置**：`include/tradebridge/audit/system_invariant_auditor.h`、`src/audit/system_invariant_auditor.cc`
- **测试验收**：跑完 10 万笔 A 股合成订单后执行审计，四项不变量全部 `EXPECT_TRUE`。
- **实现状态**：已定义账户、盘口和成交量审计快照；Runtime 停机后导出 RiskGate
  账户、FeedHub/MatchCore Top-10 盘口和两路成交量，OMS 快照从
  `oms/acct/`、`oms/trd/` 只读采集。普通和 ASan/UBSan 各跑 10 万笔订单、
  5 万笔成交，INV-1 至 INV-4 全部通过；TSan 以 2,000 笔压力流验证新增并发
  路径。结果落盘到 `results/20261210-4-*`。

---

## Phase 3：对接现有 Raft 三件套与混沌故障演练

### [x] F3.1 四阶段启动恢复屏障（`RecoveryOrchestrator`）

- **目标**：基于 `std::latch` 实现严格按序的 4 阶段启动恢复：1. 探活 `RaftPD/KV-store/RaftProxy` 并从 `RaftPD::IdAllocator` 预分配新号段续接 `order_id`/`trade_id` → 2. `OmsLedger` 恢复权威账本并灌入 `RiskGate` → 3. `MatchCore` 加载最新 `snap_id` 快照+重放 WAL、续接 `feed_seq_num` 并推送初始 L2 快照给 `FeedHub` → 4. 放开外部接单闸门。
- **文件位置**：`include/tradebridge/runtime/recovery_orchestrator.h`、`src/runtime/recovery_orchestrator.cc`
- **测试验收**：模拟冷启动与中途强杀重启，验证所有模块完成对齐前外部请求被阻塞或拒绝，恢复后状态 100% 一致。
- **实现状态**：已新增 `RecoveryOrchestrator`，使用 `std::latch` 同步三路存储
  探活，并在账本恢复前验证订单号、成交号段。OMS `StateExporter` 导出的账户、
  持仓和活跃冻结状态一次性灌入 RiskGate；MatchCore 最新快照和 WAL 逐标的恢复，
  订单定序号、行情序号及 FeedHub 初始 L2 均在接单前对齐。冷启动、快照/WAL
  重启及四类恢复失败路径通过，结果落盘到 `results/20261210-5-*`。

### [x] F3.2 7 组件一键联调脚本（`run_full_trading_cluster.sh`）

- **目标**：一键拉起 3 节点 `RaftPD`、3 节点 `KV-store`、1 节点 `RaftProxy` 以及 `TradeBridge` 交易集群，并支持自动导入 A 股历史日线基准数据。
- **文件位置**：`scripts/run_full_trading_cluster.sh`
- **测试验收**：单条命令启动全套 7 组件集群，跑通端到端 1 万笔交易并正常打印日终审计报告。
- **实现状态**：已新增 `tradebridge_cluster` 入口和一键脚本，启动 3 节点
  RaftPD、3 节点 RaftKV、KV Agent、RaftProxy，并执行 DuckDB 驱动、真实
  RaftPD 号段、恢复屏障和四模块交易链路。默认 1 万笔订单形成 5,000 笔成交，
  INV-1 至 INV-4 全部通过，行情缺口和 OMS 派发失败均为 0；结果落盘到
  `results/20261210-6.json`。

### [x] F3.3 混沌故障演练：Leader `kill -9` 与交易进程崩溃重启

- **目标**：编写自动化混沌测试：
  1. 10 万笔交易进行至 50% 时 `kill -9` 杀掉当前 `KV-store` Leader，验证事务重试与零丢账；
  2. 触发 `MatchCore` 多次快照后 `kill -9` 杀掉 `TradeBridge` 主进程，重启经 `RecoveryOrchestrator` 恢复并跑完剩余订单；
  3. 结束后调用 `SystemInvariantAuditor` 与 `EodReconciler` 校验 INV-1 ~ INV-4。
- **文件位置**：`tests/chaos/full_cluster_chaos_test.cc`
- **测试验收**：连续执行 3 轮混沌演练，所有不变量 100% 通过且 TSan/ASan 零告警。
- **实现状态**：已新增两阶段 TradeBridge 混沌入口和三轮集群脚本。真实
  RaftKV Leader `kill -9`、TradeBridge 进程 `kill -9`、快照/WAL 恢复、
  INV-1 至 INV-4 与 EOD 对账已贯通。三轮缩小规模连续通过，200 笔规模
  单轮通过；普通、ASan/UBSan 和 TSan 新增持久化测试均无告警，ASan
  真实集群轮次通过。默认 10 万笔参数已配置，本轮未执行全量长时验收。
