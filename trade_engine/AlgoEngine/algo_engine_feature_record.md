# 算法交易与智能拆单引擎（AlgoEngine）逐特性开发与验收清单（Rev 2）

本清单将 `trade_engine/AlgoEngine/` 拆分为 **5 个阶段（Phase 0–4）、18 个细粒度 Feature**，基于 **C++20**，严格遵守 **五桶严格守恒、对齐 `gateway::protocol` 与 A 股规则、零强耦合外部引擎** 约束。

> **状态说明**：已完成首轮 `Gemini Helium (High)` 审查并按全部 P0/P1/P2 意见重构；当前全部特性仍为待开发（`[ ]`）。

---

## Phase 0：工程脚手架与领域契约

### [x] F0.1 初始化 `trade_engine/AlgoEngine` CMake 工程

- **目标**：搭建 `algo_engine`（`STATIC`，alias `algo::engine`），`target_compile_features(... PUBLIC cxx_std_20)`，仅单向链接 **`trading_common::trading_common`**；配置 `-Wall -Wextra -Wpedantic -Werror` 及 ASan/UBSan 预设。
- **文件位置**：`trade_engine/AlgoEngine/CMakeLists.txt`、`include/algo/`、`src/`、`tests/`
- **核心约束**：不反向依赖 `BacktestEngine`、`MarketMaker` 或 `common/sbe`；文中 `PretradeRisk` 命名统一对齐仓库。
- **测试验收**：独立构建通过 `smoke_test`。

### [x] F0.2 抽象注入接口、方向性 Tick 舍入与 `ChildOrderSnapshot`

- **目标**：冻结 `IOrderSender`（含 `IsConnected()`、`SendNewOrder == false` 无副作用契约）、`IMarketDataView`（含涨跌停价与自身成交扣减口径）、`IClock`、`ReportKind`（含 `kCancelReject`）、`ChildOrderSnapshot`、交易时段连续时间映射，以及 `FloorPriceToTick`/`CeilPriceToTick`。
- **文件位置**：`include/algo/interfaces.h`、`include/algo/types.h`、`include/algo/price_utils.h`
- **测试验收**：单测验证 `Floor`/`Ceil` 永不越过 `limit_price` 或涨跌停；交易日历正确跳过 11:30–13:00 午休。

---

## Phase 1：父子单管理、层级时间轮与运行时内核

### [x] F1.1 `ParentOrderManager` 与五桶严格守恒不变量

- **目标**：实现父单 FSM（含 `kCompletedWithResidue`）与每步可开启的五桶守恒断言：`filled + pending_new_leaves + live_leaves + pending_cancel_leaves + remaining == total_qty`；买单残量 `< lot_size` 转 `kCompletedWithResidue`（禁发买方零股），卖单允许最后一片零股卖出。
- **文件位置**：`include/algo/parent_order_manager.h`、`src/parent_order_manager.cc`
- **测试验收**：覆盖所有合法/非法转移、买单零股拦截、卖单零股尾单与 `SendNewOrder == false` 回滚。

### [x] F1.2 `ChildOrderTracker`（`trade_id` 幂等 / `CancelReject` / 延迟撤单）

- **目标**：无 `cum_qty` 协议下使用 `(child_id, trade_id)` 幂等去重并交叉校验 `leaves_qty`；实现 `kCancelReject` 回退 `kLive`（已全成保持 `kFilled`）；`kPendingNew` 阶段撤单置 `cancel_pending_ack = true`，待 `kAck` 回填 `order_id` 后自动补发撤单。
- **文件位置**：`include/algo/child_order_tracker.h`、`src/child_order_tracker.cc`
- **测试验收**：覆盖重复 `Fill`、`kCancelReject`、先成后撤、`kPendingNew` 撤单延迟补发与 `leaves_qty` 异常对账暂停。

### [x] F1.3 三级层级时间轮定时器（`HierarchicalTimerWheel`）

- **目标**：固定 3 层槽位（L0: 1000×1ms, L1: 60×1s, L2: 1440×1min），总内存 `< 100 KiB` 覆盖全天，基于注入 `IClock` 支持 `Schedule`/`Cancel`/`AdvanceTo(now_ms)`。
- **文件位置**：`include/algo/timer_wheel.h`、`src/timer_wheel.cc`
- **测试验收**：10,000 随机定时器（跨 ms/s/min 级联）并随机取消一半，断言触发精确无泄漏。

### [x] F1.4 前置参数校验与运行时控制（暂停/恢复/强撤）

- **目标**：校验 `participation_rate ∈ (0, 1)`、`lot_size > 0`、买单 `total_qty % lot_size == 0`、`limit_price == 0` 哨兵豁免（非 0 须 tick 对齐）；实现 `PauseParent`/`ResumeParent`/`CancelParent`/`CancelAll`。
- **文件位置**：`include/algo/algo_engine.h`、`src/algo_engine.cc`
- **测试验收**：非法参数（含 `r == 1.0`、买单非整手）立即 `kRejected`；强撤覆盖 `kPendingNew` 与 `kLive`。

---

## Phase 2：核心拆单执行算法

### [x] F2.1 `TwapExecutor`（连续交易时间切片 + 可复现扰动）

- **目标**：按剔除午休的连续交易时间片均匀分配，支持固定种子随机时间/数量抖动、`lot_size` 对齐与卖方零股尾单处理。
- **文件位置**：`include/algo/executors/twap_executor.h`、`src/executors/twap_executor.cc`
- **测试验收**：跨 11:30–13:00 午休无集中补单；同种子输出 100% 一致；计划总量严格等于 `total_qty`。

### [x] F2.2 `VwapExecutor`（U 型分时曲线 + `max_catchup_participation` 上限）

- **目标**：按归一化交易时段成交量分布推进目标进度，强制施加 `max_catchup_participation` 追赶上限防冲击。
- **文件位置**：`include/algo/executors/vwap_executor.h`、`src/executors/vwap_executor.cc`
- **测试验收**：U 型量曲线下发单占比严格吻合；大幅欠执行恢复后不超过追赶上限。

### [x] F2.3 `PovExecutor`（累计他方成交量口径 + 扣减在途量）

- **目标**：严格限制 `r ∈ (0, 1)`，使用 `target_cum = floor(r / (1 - r) * cum_other_vol)`，增量 = `max(0, target_cum - filled_qty - active_qty)`；验证自成交剔除机制消除正反馈。
- **文件位置**：`include/algo/executors/pov_executor.h`、`src/executors/pov_executor.cc`
- **测试验收**：注入自身大额成交验证零正反馈加单；突发脉冲成交下严格扣除在途活跃量。

### [x] F2.4 `IcebergExecutor`（隐藏总量与被动补单）

- **目标**：任一时刻最大暴露在途量 ≤ `display_qty`，支持随机露单量抖动与最大补单轮次限制。
- **文件位置**：`include/algo/executors/iceberg_executor.h`、`src/executors/iceberg_executor.cc`
- **测试验收**：10,000 股父单 / 500 股露单全程在途量 ≤ 500 股直到完成。

---

## Phase 3：高级执行策略、独立风控守护与 TCA

### [x] F3.1 `SniperSweepExecutor`（盘口流动性 `kIOC` 扫单）

- **目标**：监听 L2 盘口变化，对手盘满足 `limit_price` 且深度达阈值时发出 `kIOC` 子单扫除流动性。
- **文件位置**：`include/algo/executors/sniper_executor.h`、`src/executors/sniper_executor.cc`
- **测试验收**：优于限价精准触发 `kIOC`；不满足限价保持静默。

### [x] F3.2 动态追价阶梯（`ChasePolicy`）

- **目标**：`Passive` → `Mid` → `Cross` 三级追价，强制经 `FloorPriceToTick`/`CeilPriceToTick` 对齐并严格受 `limit_price` 与涨跌停约束。
- **文件位置**：`include/algo/chase_policy.h`、`src/chase_policy.cc`
- **测试验收**：单边行情上涨下买单逐级追价并在触及 `limit_price`/涨停时精确止步。

### [x] F3.3 独立 `RiskGuard`（拒单退避 / 撤单比 / 断线冻结 / 偏离熔断）

- **目标**：独立拆出 `RiskGuard` 模块（避免臃肿 `algo_engine.cc`），监测连续拒单、撤单比、价格偏离与连接状态，触发时立即转 `kPaused` 并告警。
- **文件位置**：`include/algo/risk_guard.h`、`src/risk_guard.cc`
- **测试验收**：逐项触发四类条件断言零新单漏出。

### [x] F3.4 实时 TCA 归因（`ExecutionMetrics`，统一成本符号）

- **目标**：统一“正数 = 不利成本/滑点，负数 = 改善”，处理开盘无盘口 `arrival_price` 回退，计算 Arrival 滑点（bps）、Market VWAP 偏差与实施差额（IS）。
- **文件位置**：`include/algo/execution_metrics.h`、`src/execution_metrics.cc`
- **测试验收**：买卖双向手算序列核对精度误差 < 0.01 bps。

---

## Phase 4：不变量压测、基准与联调验收

### [ ] F4.1 100,000 事件随机竞态不变量 Fuzz 测试

- **目标**：随机注入部分成交、先成后撤、`kCancelReject`、重复 `trade_id`、乱序回报、`SendNewOrder == false` 与 `kPendingNew` 撤单。
- **文件位置**：`trade_engine/AlgoEngine/tests/invariant_fuzz_test.cc`
- **测试验收**：5 种算法全程五桶守恒严格成立，ASan+UBSan 零违规。

### [ ] F4.2 合成行情执行质量与自成交剔除对比基准

- **目标**：在震荡/单边上涨/下跌三种合成 L2 行情下对比 5 种算法 TCA，并验证单事件处理延迟（ns/event）。
- **文件位置**：`trade_engine/AlgoEngine/tests/bench/algo_quality_bench.cc`
- **测试验收**：输出定量 TCA 与延迟对比报告。

### [ ] F4.3 `gateway::protocol` 薄适配器与端到端联调

- **目标**：链接 `gateway::protocol`（不改 `gateway` 源码），在回环 mock server 下验证 `order_id` 回填、无 `cum_qty` 推算与 `RejectMessage(kCancelOrder)` 映射。
- **文件位置**：`trade_engine/AlgoEngine/tests/integration/gateway_adapter_test.cc`
- **测试验收**：TWAP/Iceberg/POV 全流程正常收尾。

### [ ] F4.4 断线恢复与在途子单快照对账测试

- **目标**：基于 Phase 1 冻结的 `ChildOrderSnapshot` 导入在途状态，重建五桶并恢复执行。
- **文件位置**：`trade_engine/AlgoEngine/tests/recovery_test.cc`
- **测试验收**：恢复后总成交量严格等于 `total_qty`（零重复发单）。
