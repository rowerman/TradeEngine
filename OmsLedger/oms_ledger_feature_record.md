# 订单管理与清结算账本（OmsLedger）逐特性开发与验收清单（v2 对齐版）

本清单将 `OmsLedger` 拆分为 **4 个阶段、11 个可独立编码与验证的 Feature**。本模块作为全系统**唯一权威账本**，全面对接 `trading_common` 与 `RaftProxy` MVCC 事务。

---

## Phase 0：工程脚手架

### [x] F0.1 初始化 C++20 工程并接入 `trading_common`

- **目标**：创建 `omsledger` 工程骨架，链接 `trading_common` 与 `RaftProxy` 客户端库，启用 ASan/TSan。
- **文件位置**：`CMakeLists.txt`、`include/omsledger/`、`src/`、`tests/`
- **测试验收**：`smoke_test` 编译通过并运行成功。

---

## Phase 1：基于 `std::variant` 的强类型订单状态机

### [x] F1.1 强类型 `OrderState`（含 `orig_freeze_price`）与 `overloaded` 访问者

- **目标**：用 `std::variant` 建模订单 5 个状态，并在 `StateWorking` 中保存
  原始冻结价 `orig_freeze_price` 和接单时固化的 maker/taker 费率条款，
  确保成交价格改善与双方费用结算可精确追溯。
- **文件位置**：`include/omsledger/state/order_state.h`
- **测试验收**：验证各状态编译期穷举、大小与 `IsTerminal()` 判定正确。

### [x] F1.2 状态机跃迁规则与乱序回报吸收（`OrderStateMachine`）

- **目标**：消费 `trading::MatchEvent`（双边 `TradeEvent` 与单边 `OrderAck/Canceled/Rejected`），安全吸收重复与乱序到达的回报。
- **文件位置**：`include/omsledger/state/state_machine.h`、`src/state/state_machine.cc`
- **测试验收**：构造“部分成交 → 撤单”、“全成 → 迟到撤单拒绝”、“重复 `trade_id`”等乱序用例，验证最终状态精确。

### [x] F1.3 客户端幂等键校验器（`IdempotencyGuard`）

- **目标**：通过 `oms/idem/{account_id}/{client_order_id}` 防止重试生成重复订单，并接入 `RaftPD::IdAllocator` 号段分配全局单调递增 `order_id`（重启不回退）。
- **文件位置**：`include/omsledger/state/idempotency.h`、`src/state/idempotency.cc`、`tests/state/idempotency_test.cc`
- **测试验收**：同 `(account_id, client_order_id)` 连续提交两次返回完全相同的 `order_id`；并发写入冲突时返回 KV 中胜出的订单号。

---

## Phase 2：C++20 协程编排与无锁队列唤醒桥接

### [x] F2.1 `RiskAwaiter` 与 `PendingRiskTable` 唤醒桥

- **目标**：打通前端 C++20 协程与后端 `RiskGate` 无锁线程的异步衔接：下单/撤单协程严格以唯一 `req_id` 注册 `std::coroutine_handle<>` 挂起（防止同 `order_id` 并发撤单撞车），风控结果返回时由 `CallbackLoop` 安全 `resume()`。
- **文件位置**：`include/omsledger/coro/risk_awaiter.h`、`src/coro/risk_awaiter.cc`、`tests/coro/risk_awaiter_test.cc`
- **测试验收**：并发挂起与随机乱序唤醒 10,000 个协程；早到结果、重复 `req_id`、投递失败和协程撤销均无悬空句柄，ASan/TSan 零告警。

### [x] F2.2 `OrderCoroPipeline`（支持新单与撤单协程流水线）

- **目标**：串联“幂等检查 → 固化订单 maker/taker 费率 → 组装
  `RiskOrderRequest` → `co_await` `RiskGate` 校验 → `RaftProxy` 单事务
  原子落盘 `Working + 冻结额度` → 投递 `MatchCore`”，同时支持新单与撤单
  指令。撤单不产生成交费用，费率条款可保持默认值。
- **文件位置**：`include/omsledger/coro/order_pipeline.h`、`src/coro/order_pipeline.cc`、`tests/coro/order_pipeline_test.cc`
- **测试验收**：Mock 风控环境下并发跑 1,000 笔新单与 1,000 笔撤单协程，验证通过/拒绝、幂等失败、风控字段不匹配、落盘失败和投递失败路径，ASan/TSan 零告警。

### [x] F2.3 回报分发器（`ReportDispatcher`）

- **目标**：消费 `MatchCore::Egress` 吐出的原始 `trading::MatchEvent`，按
  `order_id` 驱动状态机并触发清结算事务。原始 `TradeEvent` 不携带手续费，
  费率由 OmsLedger 的订单记录提供。
- **文件位置**：`include/omsledger/coro/report_dispatcher.h`
- **测试验收**：端到端模拟挂单 → 部分成交 → 撤单事件流，验证状态机同步推进。

### [x] F2.4 MatchCore Egress 回报适配器

- **目标**：实现 `omsledger::MatchCoreEventAdapter`，作为 `matchcore::MatchEventSink` 接收 Egress 分发的 `trading::MatchEvent`；在 Egress 调用返回前复制事件并写入 `ReportDispatcher` 的有界输入队列，保持 FIFO 与完整 variant 类型。
- **文件位置**：`include/omsledger/integration/matchcore_event_adapter.h`、`src/integration/matchcore_event_adapter.cc`、`tests/integration/matchcore_event_adapter_test.cc`、`CMakeLists.txt`
- **核心约束**：入口队列满时阻塞反压，不静默丢弃；适配器不重新生成 `trade_id`，直接使用 Egress 已分配的全局成交号；`OrderAckEvent`、`TradeEvent`、`OrderCanceledEvent`、`OrderRejectedEvent` 全部透传。
- **测试验收**：连续注入四种 `MatchEvent` 并验证类型、字段和顺序无损；并发生产/消费下 TSan 零告警，`trade_id` 保持不变且重复投递边界清晰。

---

## Phase 3：`RaftProxy` 唯一权威 MVCC 清结算

### [x] F3.1 `SettlementEngine` 双边成交原子清算事务

- **目标**：收到双边 `trading::TradeEvent` 后，根据双方订单实际 maker/taker
  角色和 `OrderRecord.fee_terms` 分别计算 `maker_fee`、`taker_fee`，在单个
  `RaftProxy` MVCC 事务中原子更新买方/卖方 `oms/acct/{id}/bal` 与
  `pos/{symbol}`（按 `orig_freeze_price` 退还买方差额）、双方
  `oms/ord/{id}` 与 `oms/trd/{date}/{trade_id:020d}`。
- **文件位置**：`include/omsledger/clearing/settlement_engine.h`、`src/clearing/settlement_engine.cc`
- **测试验收**：在真实 `RaftProxy` + `KV-store` 集群上并发清算 1,000 笔交叉成交，期间强杀 1 个 `KV-store` Leader，验证零双花、买卖双方资金与持仓 100% 守恒。
- **实现状态**：已实现稳定账本记录编解码、`SettlementEngine` 和真实
  `RaftProxy` 事务工厂；8 项清算单元测试通过，三节点集成测试在 KV Leader
  故障切换后完成 1,000 笔清算，最终余额、持仓、成交明细和重复成交幂等校验通过。

### [x] F3.2 权威启动恢复与 `StateExporter`（向 `RiskGate` 导出初始头寸）

- **目标**：重启时从 `KV-store` 扫描全部 `oms/acct/` 与未达终态的 `oms/ord/`，导出全量账户余额、持仓与活跃挂单冻结记录供联动层一次性灌入 `RiskGate`。
- **文件位置**：`include/omsledger/clearing/state_exporter.h`、`include/omsledger/storage/raftproxy_txn_store.h`
- **测试验收**：模拟重启导出状态灌入空 `RiskGate`，随后补发成交与撤单回报，校验内存头寸与 KV 账本 100% 一致。
- **实现状态**：已实现事务内 MVCC 前缀扫描、账户/持仓/Working 挂单恢复与
  `RiskGateway::LoadInitialState()` 灌入；8 项导出单元测试、ASan/TSan 16 项
  回归通过，真实三节点集群在 Leader 故障切换后完成 1,000 笔清算并成功导出
  2,000 个账户。

---

## Phase 4：日终轧差对账与审计报表

### [x] F4.1 `EodReconciler`（`std::jthread` + `std::format`）

- **目标**：后台定时或手动触发扫描 `oms/trd/{date}/`，核对
  `Σ(买方资金流出) == Σ(卖方资金流入 + maker_fee + taker_fee)` 与全账户
  余额守恒，用 `std::format` 输出结构化报表并归档至 `oms/eod/{date}`。
- **文件位置**：`include/omsledger/clearing/eod_reconciler.h`、`src/clearing/eod_reconciler.cc`
- **测试验收**：故意篡改 KV 中某账户 1 分钱余额，验证 `EodReconciler` 精准报警并定位差异账户。
- **实现状态**：已实现单快照成交、账户与订单扫描，逐笔现金流和手续费
  恒等式及订单费率交叉校验，干净余额基线与新增成交对齐，Working 买单
  冻结额校验，`std::format` 报表归档及 `std::jthread` 定时触发；单元测试
  验证篡改后精确定位账户并持续报警。
