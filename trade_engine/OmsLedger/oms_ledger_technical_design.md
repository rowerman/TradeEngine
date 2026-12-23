# 基于严谨状态机与 MVCC 分布式事务的 OMS 与清结算账本技术设计文档（v2 架构对齐版）

## 1. 项目概述与设计目标

本项目旨在使用现代 C++（**C++20**）从零构建面向金融交易系统的订单管理与清结算账本服务（**Order Management System & Clearing Ledger**，下文简称 **OmsLedger**）。

在全系统架构对齐后，`OmsLedger` 承担**全局唯一的权威账本（Single Source of Truth for Accounts, Positions & Orders）与顶层业务入口**职责：
- **唯一账户持久化源**：所有账户资金、持仓、订单主状态与成交流水统一由 `OmsLedger` 通过 [RaftProxy](https://github.com/rowerman/RaftProxy) 的 MVCC 事务落盘至 [KV-store](https://github.com/rowerman/KV-store)，`RiskGate` 不再独立写账户 KV，彻底消除两本账冲突；
- **全局 `order_id` 分配、费率固化与幂等入口**：在接单阶段完成
  `client_order_id` 幂等去重并分配全局唯一 `order_id`，确定该订单的
  maker/taker 费率条款，构造 `trading::RiskOrderRequest` 发往 `RiskGate`；
- **消费双边 `TradeEvent` 原子清算**：直接消费 `MatchCore::Egress` 吐出的双边 `trading::TradeEvent`，在单个 `RaftProxy` 事务中按 `orig_freeze_price` 完成买方差额退还、卖方入账、双方持仓交割与订单状态更新。

### 1.1 核心能力清单

- **强类型订单状态机**：基于 `std::variant` + `std::visit` 建模，覆盖 `Created -> Working -> Filled / Canceled / Rejected`，记录 `orig_freeze_price` 以支持成交价格改善时的精确资金解冻。
- **C++20 协程异步编排与队列唤醒桥接**：通过 `CoroTask<T>` 编排“幂等检查 → 订单落盘 → 投递 `RiskGate` 等待 `RiskDecision`”的异步链路，并用事件桥接器将底层无锁队列回报映射回协程 `std::coroutine_handle<>` 唤醒。
- **双边成交原子 MVCC 清结算**：利用 `RaftProxy` 分布式事务，保证单笔成交的买方实扣/退差、卖方入账、双方持仓变动与 `oms/trd/{date}/{trade_id}` 幂等键原子生效。
- **手续费唯一来源**：订单费率在接单时由 OmsLedger 固化并持久化；MatchCore
  和 Egress 只产生不含手续费的原始 `TradeEvent`，实际 maker/taker 费用在
  清算阶段由 OmsLedger 计算并写入成交明细。
- **权威启动恢复导出**：重启时从 `KV-store` 恢复全部账户余额、持仓及未达终态的活跃挂单，并导出 `InitialAccountState` 供联动层灌入 `RiskGate` 重建内存头寸。
- **日终轧差对账（EOD Clearing）**：`std::jthread` + `std::stop_token` 定时扫描当日全部 `oms/trd/{date}/`，核对总账资金守恒并用 `std::format` 输出结构化审计报告。
- **MatchCore Egress 回报适配**：实现 `MatchEventSink` 适配器，将 Egress 分发的全部 `MatchEvent` 有序复制到 `ReportDispatcher` 输入队列。

### 1.2 核心技术选型总览

| 架构层次 | 核心技术方案 | 关键设计考量 |
| :--- | :--- | :--- |
| 开发语言与构建 | C++20 + CMake + GoogleTest + `trading_common` | 实战 `std::variant`/`std::visit`、C++20 协程、`std::jthread`/`std::stop_token`、`std::format` |
| 状态机建模 | `std::variant<State...>` + `overloaded` 访问者模式 | 强类型隔离各状态独有字段，内置 `orig_freeze_price` 防冻结资金泄漏 |
| 异步编排模型 | C++20 协程（`CoroTask<T>`）+ `PendingRiskTable` 回调唤醒桥 | 清晰衔接前端异步协程与后端无锁队列，杜绝悬空协程句柄 |
| 持久化与事务层 | `RaftProxy` MVCC 事务 + `KV-store`（唯一权威账本） | 彻底消除多模块双写冲突，保证跨账户资金划转强一致 |
| Egress 回报接入 | `MatchEventSink` 适配器 + 有界无锁回报队列 | 复制 Egress 临时事件并保持 FIFO，队列满时无锁退避反压 |

---

## 2. 整体分层架构与业务流转

### 2.1 系统分层架构

```text
+-------------------------------------------------------------------+
| 交易客户端 / 合成压测驱动器 (NewOrder / CancelOrder / Query) |
+-------------------------------------------------------------------+
 |
 v
+-------------------------------------------------------------------+
| [Layer 1] 幂等接入与协程编排层 (OrderCoroPipeline) |
| - 事务校验 oms/idem/ 去重 -> 分配 order_id -> 固化费率 -> RiskOrderRequest|
| - 挂起协程等待 RiskGate 返回 RiskDecision (通过 PendingRiskTable) |
+-------------------------------------------------------------------+
 | trading::RiskOrderRequest (OrderCommand + OrderFeeTerms)
 v
+-------------------------------------------------------------------+
| [Layer 2] 强类型订单状态机 (OrderStateMachine - std::variant) |
| - 维护 orig_freeze_price，吸收乱序/重复 MatchEvent 回报 |
+-------------------------------------------------------------------+
| MatchCore::Egress -> MatchCoreEventAdapter -> 有界回报队列
| 接收双边 TradeEvent / OrderEvent，保留全局 trade_id
 v
+-------------------------------------------------------------------+
| [Layer 3] MVCC 清结算引擎 (SettlementEngine -> RaftProxy 事务) |
| - 单事务原子更新: 买方/卖方余额+持仓、双方订单状态、oms/trd/ 幂等键|
+-------------------------------------------------------------------+
 |
 v (std::jthread 后台定时)
+-------------------------------------------------------------------+
| [Layer 4] 日终轧差与重启导出 (EodReconciler & StateExporter) |
| - Scan oms/trd/{date}/ 核对总账；重启时向 RiskGate 导出初始头寸 |
+-------------------------------------------------------------------+
```

### 2.2 协程与底层无锁队列的唤醒桥接

为解决“前端 C++20 协程”与“后端 `RiskGate` 无锁分片线程”的异步衔接问题：
1. 下单协程构造 `trading::OrderCommand`（分配唯一 `req_id`，新单通过
   `RaftPD::IdAllocator` 号段分配全局单调 `order_id`），OmsLedger 根据账户、
   方向及费率规则确定 `trading::OrderFeeTerms`，再组装
   `trading::RiskOrderRequest`。撤单费率条款可保持默认值，因为撤单不产生
   成交费用。请求在 `PendingRiskTable` 中以 **`req_id`** 为键注册
   `RiskAwaiter` 后推入对应 `RiskShard` 队列并 `co_await` 挂起。
   `PendingRiskTable` 在构造期一次性预分配固定容量槽位表，以 `req_id` 低位
   作为开放寻址起点，槽位控制字携带 generation 和原子生命周期状态；
   `RiskAwaiter` 只保存轻量槽位句柄，不持有共享指针。
2. `RiskShard` 完成微秒级风控校验后，将 `(req_id, RiskDecision)` 写回结果队列。
3. `OmsLedger` 的 `CallbackLoop` 调用 `Complete()` 将结果写入槽位并压入
   无锁 SPSC 完成队列，再由同一单线程循环调用 `RunCallbacks()` 恢复协程：
   若被拒则更新为 `StateRejected`；若通过则**先在单个 `RaftProxy` 事务中
   原子写入 `oms/ord/{id}=Working` + `oms/acct/{id}/bal`
   （`available -= freeze, frozen += freeze`）**，事务落盘后再投递
   `MatchCore`，彻底杜绝 `kill -9` 冻结窗口撕裂。
4. `RiskAwaiter::Submit` 使用模板构造的固定内联函数对象与原始函数指针，
   消除 `std::function` 类型擦除和每请求堆分配。

### 2.3 MatchCore Egress 回报适配器

`omsledger::MatchCoreEventAdapter` 实现 `matchcore::MatchEventSink`，由联动层注入 `EgressRouter`：

1. `PublishMatchEvent(const trading::MatchEvent&)` 在 Egress 单线程中同步调用，适配器必须在返回前复制事件到 `ReportDispatcher` 的有界输入队列。
2. 队列支持多生产者写入、`ReportDispatcher` 单消费者读取，保持 FIFO；队列满时通过无锁退避反压，不能丢弃订单状态或成交清算事件。
3. 适配器不改写事件字段，尤其不得重新生成 `trade_id`；下游结算直接使用 Egress 分配的全局成交号执行幂等事务。
4. `OrderAckEvent`、`TradeEvent`、`OrderCanceledEvent`、`OrderRejectedEvent` 均须完整透传，由状态机按事件类型处理。

---

## 3. 核心 C++20 机制与状态机设计

### 3.1 强类型订单状态机（含 `orig_freeze_price`）

```cpp
namespace oms {

struct StateCreated  { trading::Qty req_qty; trading::Price limit_price; };
struct StateWorking  { trading::Qty leaves_qty; trading::Qty cum_qty;
                       trading::Price orig_freeze_price; int64_t frozen_cash;
                       trading::OrderFeeTerms fee_terms; };
struct StateFilled   { trading::Qty filled_qty; trading::Price avg_price; int64_t total_fee; };
struct StateCanceled { trading::Qty filled_qty; trading::Qty canceled_qty; };
struct StateRejected { trading::RejectReason reject_reason; };

using OrderState = std::variant<
    StateCreated, StateWorking, StateFilled, StateCanceled, StateRejected>;

} // namespace oms
```

### 3.2 乱序回报与幂等去重规则

1. **重复成交回报**：以唯一键 `oms/trd/{date}/{trade_id}` 作为分布式幂等锁，同一 `trade_id` 重复到达时事务内直接识别并返回成功，绝不二次划账。
2. **终态保护**：处于 `StateFilled` / `StateCanceled` / `StateRejected` 终态的订单，忽略后续迟到的冗余状态事件并写入审计日志。

### 3.3 手续费归属与计算

- OmsLedger 是订单费率的唯一决策者。接单时根据账户、方向、品种和业务规则
  解析出 maker/taker 两档费率，并作为 `OrderRecord` 的不可变条款持久化。
- RiskGate 通过 `RiskOrderRequest` 获取同一费率快照。买方下单时成交角色尚未
  确定，按两档较大费率保守预冻结；成交后按实际 maker/taker 角色释放。
- MatchCore 和 Egress 不计算费用。Egress 分发的原始 `TradeEvent` 只包含
  成交价、数量、订单和账户等成交事实。
- `SettlementEngine` 收到原始 `TradeEvent` 后，根据双方 `order_id` 对应的
  `OrderRecord.fee_terms` 选择 maker/taker 费率，分别计算买方和卖方实际
  费用，并写入成交清算明细。

---

## 4. 权威 KV-store 键空间与 MVCC 事务规范

全系统所有资金与订单键空间严格统一如下（修复旧版中 `oms/trade/` 与 `oms/trd/` 混用问题）：

| 数据类型 | Key 编码格式 | Value 内容 | 事务语义 |
| :--- | :--- | :--- | :--- |
| 客户幂等映射 | `oms/idem/{account_id}/{client_order_id}` | `order_id` | 接单入口事务写入，防止重试生成双单 |
| 订单主状态 | `oms/ord/{order_id:020d}` | `OrderRecord`（含 `orig_freeze_price`、`fee_terms` 与 `OrderState`） | 状态跃迁与资金清算同事务更新 |
| 成交清算明细 | `oms/trd/{date}/{trade_id:020d}` | `maker_ord, taker_ord, buyer, seller, price, qty, maker_fee, taker_fee` | 唯一 `trade_id` 幂等防重入，方便按日 `Scan` 轧差 |
| 账户资金主账本 | `oms/acct/{account_id}/bal` | `available_cash, frozen_cash, version` | **全局唯一权威资金账本** |
| 账户持仓主账本 | `oms/acct/{account_id}/pos/{symbol_id}` | `available_qty, frozen_qty, avg_cost` | **全局唯一权威持仓账本** |
| 日终对账报告 | `oms/eod/{date}` | 轧差摘要与校验和 | `std::jthread` 日终任务归档 |

**单笔双边成交清算事务（消费 `trading::TradeEvent`）**：
在单个 `RaftProxy` MVCC 事务内原子执行：
1. 检查 `oms/trd/{date}/{trade_id:020d}` 是否已存在（存在则幂等跳过）。
2. 根据买方订单的 `orig_freeze_price` 和 `fee_terms`，确定其实际
   maker/taker 角色与 `buyer_fee`，更新买方 `oms/acct/{buyer}/bal`
   （`frozen_cash -= orig_freeze_price * qty`，差额退回
   `available_cash`，实扣 `exec_price * qty + buyer_fee`）与
   `pos/{symbol_id}`（`available_qty += qty`）。
3. 根据卖方订单的 `fee_terms` 确定实际 maker/taker 角色与 `seller_fee`，
   更新卖方 `oms/acct/{seller}/pos/{symbol_id}`（`frozen_qty -= qty`）与
   `bal`（`available_cash += exec_price * qty - seller_fee`）。
4. 更新 `oms/ord/{maker_order_id}` 与 `oms/ord/{taker_order_id}` 的最新状态，并写入 `oms/trd/{date}/{trade_id:020d}`。

---

## 5. 工程目录结构与分阶段开发路线图

### 5.1 工程目录结构

```text
omsledger/
├── CMakeLists.txt           # 依赖 trading_common、MatchCore 接口与 RaftProxy 客户端
├── include/omsledger/
│   ├── state/               # order_state.h, state_machine.h, idempotency.h
│   ├── coro/                # order_pipeline.h, risk_awaiter.h, report_dispatcher.h
│   ├── clearing/            # settlement_engine.h, eod_reconciler.h, state_exporter.h
│   ├── storage/             # raftproxy_txn_store.h
│   └── integration/         # matchcore_event_adapter.h
├── src/
└── tests/
    ├── unit/                # 状态机跃迁、价格改善退差、乱序吸收、协程唤醒桥测试
    └── chaos/               # 并发清算期间强杀 KV-store Leader，验证 MVCC 事务原子性
```

### 5.2 分阶段开发路线图

| 阶段 | 里程碑名称 | 核心交付物 | 阶段验收标准 |
| :--- | :--- | :--- | :--- |
| M1 | `std::variant` 强类型状态机 | `OrderState`（含 `orig_freeze_price`）、`OrderStateMachine`、`IdempotencyGuard` | 覆盖全部合法跃迁、价格改善计算与 10+ 种乱序回报用例 |
| M2 | C++20 协程编排、回报接入与唤醒桥 | `MatchCoreEventAdapter`、`OrderCoroPipeline`、`RiskAwaiter` + `PendingRiskTable`、`ReportDispatcher` | Egress 四类事件零丢失且顺序一致，1,000 并发协程接单与唤醒零泄漏（ASan 通过） |
| M3 | 唯一权威 MVCC 清结算 | `SettlementEngine`（单事务处理双边 `TradeEvent`）、`StateExporter`（导出初始头寸给 `RiskGate`） | 并发清算期间强杀 `KV-store` Leader，重启后买卖总资金 100% 守恒 |
| M4 | 日终轧差与审计报表 | `EodReconciler`（`std::jthread` + `std::format`） | 人工篡改 KV 中 1 分钱余额，验证对账引擎精准定位异常 `trade_id` |
