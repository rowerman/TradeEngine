# 算法交易与智能拆单引擎（AlgoEngine）技术设计文档（Rev 2）

## 1. 项目概述与设计目标

本项目旨在构建一个 **事件驱动、单线程确定性内核、C++20** 的机构级算法交易与智能拆单引擎（目录 `trade_engine/AlgoEngine/`，命名空间 `algo`，CMake target `algo::engine`），在现有柜台/交易所核心之上补齐**买方执行层**能力。

### 1.1 依赖边界与解耦决策

- 使用 **`target_compile_features(algo_engine PUBLIC cxx_std_20)`**。
- 仅单向依赖**已有** `trading_common::trading_common`（复用 `trading::Price`、`Qty`、`OrderId`、`TradeId`、`SymbolId`、`Side`、`OrderType`、`kPriceScale=10'000`、`kPriceTick=100`）；可选测试适配器依赖 `gateway::protocol`（不修改 `gateway` 源码）。
- 报单发送、行情视图、连接状态与时钟全部通过纯虚接口注入，**不强耦合** `BacktestEngine`、`MarketMaker` 或任何特定网络协议。

### 1.2 核心设计目标

- **严格五桶守恒不变量**：任意时刻必须严格满足：
  $$\text{filled\_qty} + \text{pending\_new\_leaves} + \text{live\_leaves} + \text{pending\_cancel\_leaves} + \text{remaining\_qty} \equiv \text{total\_qty}$$
  其中所有在途桶统计的是**剩余未成交量 `leaves_qty`**（绝非原始委托量），杜绝部分成交后双倍记账。
- **确定性事件驱动与单线程热路径**：状态变更、层级时间轮定时器、行情更新和回报处理都在分片线程串行执行。
- **真实对齐 A 股规则与 `gateway::wire` 协议**：覆盖买单整手（`lot_size = 100`）约束、连续交易时段偏移（跳过 11:30–13:00 午休）、方向性 `FloorToTick`/`CeilToTick` 舍入，以及无 `cum_qty`/无 `kCancelReject` 线协议下的幂等对账。

---

## 2. 整体分层架构

```text
+-------------------------------------------------------------------+
| 接入层 / 运行环境适配（可替换）                                       |
| - MockOrderSender（单元测试桩）                                     |
| - GatewayOrderSender（可选对接 gateway::protocol，不改 gateway 源码）|
+-------------------------------------------------------------------+
                |  SubmitParent / OnMarketUpdate / OnOrderReport / OnConnState
                v
+-------------------------------------------------------------------+
| [Layer 3] 执行算法策略实现层                                         |
| - TwapExecutor（按连续交易时间均匀切分 + 可复现随机扰动）             |
| - VwapExecutor（A 股 U 型曲线 + max_catchup_participation 上限）     |
| - PovExecutor（累计口径 r/(1-r) * cum_other_vol - filled - active）  |
| - IcebergExecutor（隐藏总量 + 被动补单）                             |
| - SniperSweepExecutor（跨价位盘口 kIOC 扫单）                        |
+-------------------------------------------------------------------+
                |
                v
+-------------------------------------------------------------------+
| [Layer 2] 算法运行时、订单调度与风控守护                              |
| - AlgoEngine（分片路由、事件分发、暂停/恢复/强撤）                    |
| - ParentOrderManager（五桶守恒断言 + kCompletedWithResidue 终态）    |
| - ChildOrderTracker（trade_id 去重 + leaves_qty 推导 + 撤单竞态）    |
| - RiskGuard（独立模块：拒单退避、撤单比熔断、断线冻结、偏离保护）      |
| - ChasePolicy（Passive -> Join -> Cross + Floor/Ceil 方向性舍入）    |
| - ExecutionMetrics（Arrival/VWAP/IS，明确买卖符号约定）              |
+-------------------------------------------------------------------+
                |
                v
+-------------------------------------------------------------------+
| [Layer 1] 基础契约与确定性时钟                                       |
| - IOrderSender / IMarketDataView（含涨跌停与自成交扣减）/ IClock      |
| - HierarchicalTimerWheel（3 级固定槽：ms/s/min，O(1) 覆盖全天）      |
| - ChildOrderSnapshot（对账恢复契约，Phase 1 冻结）                   |
+-------------------------------------------------------------------+
```

---

## 3. 核心契约（精确对齐 `gateway::wire` 与 A 股规则）

```cpp
enum class AlgoType : std::uint8_t { kTwap, kVwap, kPov, kIceberg, kSniperSweep };

enum class ParentState : std::uint8_t {
  kPending,
  kActive,
  kPaused,
  kCancelling,
  kCompleted,             // filled_qty == total_qty
  kCompletedWithResidue,  // 存在无法满足整手/涨跌停的合法残量终态
  kCancelled,
  kRejected,
};

enum class ChildState : std::uint8_t {
  kPendingNew,
  kLive,
  kPendingCancel,
  kFilled,
  kCancelled,
  kRejected,
};

// 对齐 trade_engine/gateway/include/gateway/protocol/order_wire.h：
// 现有 ExecReportMessage 不含 cum_qty，ExecType 无 kPartialFill/kCancelReject，
// 撤单拒绝通过 RejectMessage(cmd_type = kCancelOrder) 返回。
enum class ReportKind : std::uint8_t {
  kAck,
  kFill,          // 依据 trade_id 幂等去重 + exec_qty/leaves_qty 交叉校验
  kCanceled,
  kNewReject,
  kCancelReject,  // 必须回退至 kLive（若已全成则保持 kFilled），严禁退回 remaining_qty！
};

class IOrderSender {
 public:
  virtual ~IOrderSender() = default;
  // 返回 false 严格保证“确定未发出且无副作用”，允许立即退回 remaining_qty
  virtual bool SendNewOrder(const ChildOrderRequest& req) = 0;
  // 支持按 client_order_id 发送；若下游仅认 exchange order_id，由 tracker
  // 在 kPendingNew 阶段置 cancel_pending_ack=true 待 Ack 到达后立即补发。
  virtual bool SendCancelOrder(const CancelChildRequest& req) = 0;
  virtual bool IsConnected() const noexcept = 0;
};
```

---

## 4. 关键数学与状态机不变量

- **严格五桶守恒 + 零股规则**：
  - `SendNewOrder` 同步返回 `false` 保证无副作用，立即把 `leaves_qty` 退回 `remaining_qty`。
  - **买单整手硬约束**：A 股买单必须为 `lot_size`（默认 100 股）整数倍——前置校验拒绝非整手买单；部分成交或撤单后若买单残量 `< lot_size`，**严禁**强发零股，而是转入 `kCompletedWithResidue` 终态并告警（仅**卖单**允许最后一片一次性卖出 `< lot_size` 的零股）。
- **无 `cum_qty` 的幂等回报与 `CancelReject` 防御**：
  - 每笔 `kFill` 通过 `(child_id, trade_id)` 去重集合幂等处理，校验 `exec_qty > 0 && exec_qty <= tracked_leaves` 且 `report.leaves_qty == tracked_leaves - exec_qty`（不一致触发异常对账并暂停父单）。
  - 收到 `kCancelReject` 时绝不把残量退回 `remaining_qty`：若 `tracked_leaves > 0` 回退至 `kLive`（或触发查证），若已全成保持 `kFilled`。
  - `kPendingNew` 阶段收到撤单请求时仅置 `cancel_pending_ack = true`，待 `kAck` 携带交易所 `order_id` 到达后自动补发撤单。
- **POV 参与率公式（修复除零、正反馈与在途重复发单）**：
  - 强制约束 `participation_rate ∈ (0, 1)`（典型上限 `<= 0.5`，**严禁 `== 1.0`** 防除零）。
  - 采用**累计他方成交量口径** `cum_other_vol`（通过 `IMarketDataView` 或按本方成交 `trade_id`/量显式扣除自身成交，消除指数级正反馈）。
  - `target_cum = floor(r / (1 - r) * cum_other_vol)`，本轮新增发单上限 = `max(0, target_cum - filled_qty - active_qty)`（其中 `active_qty = pending_new_leaves + live_leaves + pending_cancel_leaves`）。
- **方向性 Tick 舍入与 `limit_price` / 涨跌停边界**：
  - 实现 `FloorPriceToTick` 与 `CeilPriceToTick`（**不**直接用远零四舍五入的 `trading::RoundPriceToTick`）：买单报价向**下**取整（防越过 `limit_price`/涨停），卖单报价向**上**取整（防越过 `limit_price`/跌停）。
  - 明确 `limit_price == 0` 哨兵语义为“无算法硬限价（仍强制受 `IMarketDataView` 提供的涨跌停价约束）”，前置校验豁免 `0`；非 `0` 必须合法对齐 tick。
- **连续交易时间轴**：`Twap`/`Vwap` 基于交易日历的**连续交易毫秒偏移量**切片，自动跳过 11:30–13:00 午休；`VwapExecutor` 强制配置 `max_catchup_participation` 防止欠执行后开盘瞬间扫穿盘口。
- **层级时间轮规格**：3 层固定槽位（L0: 1000×1ms, L1: 60×1s, L2: 1440×1min），总内存 < 100 KiB 覆盖 24 小时，O(1) 调度/取消（替代 8,640 万槽单层数组）。
- **TCA 符号约定**：统一“**正数 = 成本/不利滑点，负数 = 收益/价格改善**”：
  - 买单：`slippage_bps = (avg_fill_px - benchmark_px) / benchmark_px * 10000`；
  - 卖单：`slippage_bps = (benchmark_px - avg_fill_px) / benchmark_px * 10000`；
  - 开盘无盘口时 `arrival_price` 回退为昨收/集合竞价开盘参考价。

---

## 5. 验证策略与性能目标

- **不变量 fuzz 测试**：100,000 事件随机注入部分成交、先成后撤、`kCancelReject`、重复 `trade_id`、乱序回报与 `SendNewOrder == false`，每步断言五桶守恒成立。
- **算法质量对比**：合成 U 型量曲线与单边趋势行情下对比五大算法相对 Arrival / Market VWAP 的滑点与完成率。
- **端到端联调**：通过 `gateway::protocol` 薄适配器在回环服务下验证全生命周期（含 `order_id` 回填与 `kPendingNew` 延迟撤单）。
