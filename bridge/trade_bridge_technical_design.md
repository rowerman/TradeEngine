# 金融交易系统联动编排与 Raft 联合检验模块（TradeBridge）技术设计文档

## 1. 项目概述与设计目标

本项目是串联四大金融交易子模块（`MatchCore`、`RiskGate`、`FeedHub`、`OmsLedger`）与底层分布式存储三件套（[KV-store](https://github.com/rowerman/KV-store)、[RaftPD](https://github.com/rowerman/RaftPD)、[RaftProxy](https://github.com/rowerman/RaftProxy)）的**总控联动与联合检验模块**（下文简称 **TradeBridge**）。

在系统架构中，`TradeBridge` 解决三个“单个子模块无法独自解决”的系统级工程问题：

1. **契约收敛**：托管纯头文件公共契约库 `trading_common`，让四个业务子模块编译期完全解耦、运行期内存布局 100% 咬合；

2. **有序启停与崩溃恢复屏障**：统一编排 7 个组件（3 个 Raft 底座 + 4 个交易模块）的启动、状态对齐与优雅停机顺序，杜绝冷启动竞态与恢复状态撕裂；

3. **全局不变量联合检验**：用真实 A 股日线驱动合成订单流，结合 `KV-store` Leader 强杀与进程崩溃重启，对**资金守恒、盘口镜像一致、K 线成交量一致**三大跨模块不变量做自动化验收。

### 1.1 核心能力清单

* **`trading_common` 公共契约库**：提供 `FixedPrice` 定点数、`OrderCommand`、`RiskDecision`、`MatchEvent`（含双边 `TradeEvent`）与 48 字节 `MarketFeedFrame` 的唯一权威定义。

* **全链路队列拓扑组装（`TradingRuntime`）**：将 `OmsLedger`、`RiskGate`（M 账户分片）、`MatchCore`（Sequencer + N 标的分片 + Egress）和 `FeedHub`（SPMC 广播）通过类型安全的无锁队列总线无缝拼接。

* **四阶段启动恢复屏障（`RecoveryOrchestrator`）**：强制执行“Raft 集群健康检查 → OMS 权威账本恢复并灌入 RiskGate → MatchCore 快照重放并同步初始 L2 至 FeedHub → 打开接单闸门”。

* **A 股完整交易日驱动器（`AShareReplayDriver`）**：通过公共日线端口读取本地 DuckDB `md.daily_bar`，按昨收价注入 `RiskGate` 涨跌停和价格笼子配置；先提交盘前/开盘竞价限价单并以日线 `Open` 执行集合竞价，再运行限价/市价/IOC/FOK/撤单连续流，最后以日线 `Close` 执行收盘集合竞价并进入闭市审计。

* **跨模块混沌与不变量审计器（`SystemInvariantAuditor`）**：联动 `RaftProxy` 与 `KV-store` 真实集群，在高压交易期间注入 Leader `kill -9` 与交易进程重启，结束后执行全系统三方交叉对账。

### 1.2 核心技术选型总览

| 架构层次 | 核心技术方案 | 关键设计考量 | 
| ----- | ----- | ----- | 
| 开发语言与构建 | C++20 + CMake Superbuild / FetchContent + GoogleTest | 统一管理 4 个交易子模块与现有 `KV-store`/`RaftPD`/`RaftProxy` 依赖路径 | 
| 公共契约层 | `trading_common`（CMake `INTERFACE` 纯头文件库） | `static_assert` 强制校验结构体大小、`alignas` 与 `is_trivially_copyable_v` | 
| 启停编排层 | `std::latch` + `std::stop_source` + 分阶段状态屏障 | 保证所有模块完成恢复与快照同步前绝不放行外部订单 | 
| 联合检验层 | A 股日线合成流 + 自动化 Shell/C++ 混沌测试框架 | 复现并验证分布式存储故障下的金融账本强一致性 | 

## 2. 全局端到端拓扑与公共契约设计

### 2.1 全系统 7 组件联动拓扑

```
+-------------------------------------------------------------------+
| TradeBridge::AShareReplayDriver (A股日线驱动合成流 / CLI客户端) |
+-------------------------------------------------------------------+
 | SubmitOrder / CancelOrder
 v
+-------------------------------------------------------------------+
| [1] OmsLedger (唯一权威账本 + 协程入口 + 状态机) |
| - 分配全局 order_id，事务写 oms/idem/ & oms/ord/ |
+-------------------------------------------------------------------+
 | OrderCommand (按 account_id % M 路由)
 v
+-------------------------------------------------------------------+
| [2] RiskGate (M 个账户分片线程 - 纯内存微秒风控) |
| - 新单全流水线(含市价涨停冻结) / 撤单统计分支 |
+-------------------------------------------------------------------+
 | RiskDecision(含 req_id，回传唤醒OMS协程)
 v
 (OMS在RaftProxy单事务原子写 Working + 冻结额度后再投递 M:1 MPSC)
 v
 +---------------------------------------+
 | [3] MatchCore |
 | Sequencer -> N*MatchingShard -> Egress|
 +---------------------------------------+
 | |
 | MatchEvent (双边TradeEvent) | 48B MarketFeedFrame (连续feed_seq)
 +-------------------+----------------------+
 | |
 v v
+-----------------------------+ +-----------------------------------+
| 回传 RiskGate(按账户解冻) | | [4] FeedHub (SPMC 广播总线) |
| & OmsLedger(单事务双边清算) | | -> L2镜像 / OHLCV K线 / KV归档 |
+-----------------------------+ +-----------------------------------+
 | |
 +----------------------+--------------------+
 | (KV 键空间严格前缀隔离: oms/ | rg/ | mc/ | md/)
 v
+-------------------------------------------------------------------+
| 现有分布式存储底座: RaftProxy (MVCC事务) + RaftPD + KV-store (3节点)|
+-------------------------------------------------------------------+

```

### 2.2 `trading_common` 核心结构体契约（唯一真源）

四个子模块严禁各自重复定义消息结构，统一 `#include <trading_common/events.h>`：

```
namespace trading {

using Price = int64_t;       // 定点数: 真实价格 * 10000
using Qty = int64_t;
using OrderId = uint64_t;
using TradeId = uint64_t;
using AccountId = uint64_t;
using SymbolId = uint32_t;
using SeqNum = uint64_t;

enum class Side : uint8_t { kBuy = 0, kSell = 1 };
enum class OrderType : uint8_t { kLimit = 0, kMarket = 1, kIOC = 2, kFOK = 3 };
enum class CmdType : uint8_t { kNewOrder = 0, kCancelOrder = 1 };

struct OrderCommand {
  uint64_t req_id{0};        // 每次新单/撤单请求全局唯一，用于 PendingRiskTable 唤醒
  CmdType cmd_type{CmdType::kNewOrder};
  Side side{Side::kBuy};
  OrderType order_type{OrderType::kLimit};
  SymbolId symbol_id{0};
  OrderId order_id{0};       // 由 OmsLedger 全局分配
  AccountId account_id{0};
  Price price{0};            // Limit/IOC/FOK 为限价，Market 为 0
  Qty qty{0};
  uint64_t timestamp_ns{0};
};

struct TradeEvent {
  TradeId trade_id{0};
  SymbolId symbol_id{0};
  Side aggressor_side{Side::kBuy};
  Price exec_price{0};
  Qty exec_qty{0};
  OrderId maker_order_id{0};
  AccountId maker_account_id{0};
  Qty maker_leaves_qty{0};
  OrderId taker_order_id{0};
  AccountId taker_account_id{0};
  Qty taker_leaves_qty{0};
  uint64_t timestamp_ns{0};

  constexpr AccountId BuyerAccountId() const { return aggressor_side == Side::kBuy ? taker_account_id : maker_account_id; }
  constexpr AccountId SellerAccountId() const { return aggressor_side == Side::kBuy ? maker_account_id : taker_account_id; }
  constexpr OrderId BuyerOrderId() const { return aggressor_side == Side::kBuy ? taker_order_id : maker_order_id; }
  constexpr OrderId SellerOrderId() const { return aggressor_side == Side::kBuy ? maker_order_id : taker_order_id; }
};

// 另含 OrderAckEvent / OrderCanceledEvent / OrderRejectedEvent、
// MatchEvent (std::variant<...>)、RiskDecision 以及 48B MarketFeedFrame

static_assert(std::is_trivially_copyable_v<OrderCommand>);
static_assert(std::is_trivially_copyable_v<TradeEvent>);

} // namespace trading

```

### 2.3 MatchCore 行情桥接细节

`FeedBridge` 作为 `matchcore::MarketFeedSink` 接在 Egress 与 FeedHub 之间。
默认进程内模式直接使用 Egress 栈上的 48 字节 `MarketFeedFrame` 引用写入
FeedHub 广播总线，不增加网络编码和中间队列。联调或网络验证时可切换为
`127.0.0.1` TCP/UDP：

- TCP 接收线程使用 37 字节块读取，保留半包并调用 `feedhub::DecodeBatch`；
- 回环网络沿用 FeedHub 40 字节 `RawTickWire`，完整承载 Egress 当前的 L2
  更新、删除标志和成交字段；
- `snapshot_id` 非零的恢复快照不能由现有回环协议表达，桥接显式计数并拒绝，
  防止字段静默丢失；
- 广播总线保持单生产者写入，FeedHub 消费线程继续使用独立游标。

## 3. 四阶段启动恢复屏障（`RecoveryOrchestrator`）

为彻底消除冷启动竞态与重启状态撕裂，`TradeBridge` 强制按以下 4 个不可逾越的阶段启动系统（通过 `std::latch` 同步每阶段完成信号）：

1. **Stage 1：存储底座健康探活**

   * 探测 `RaftPD` 选主正常、3 节点 `KV-store` 读写正常、`RaftProxy` 事务端口就绪。

2. **Stage 2：权威账本恢复与风控预热**

   * `OmsLedger` 扫描 `oms/acct/` 与未达终态的 `oms/ord/` 恢复内存状态机，调用 `StateExporter` 导出全量账户余额、持仓与活跃挂单冻结记录；

   * `RiskGate` 从 `rg/cfg/risk_rules` 加载涨跌停与限流配置，并通过 `LoadInitialState(...)` 一次性灌入账户初始头寸。

3. **Stage 3：撮合恢复与行情镜像对齐**

   * `OmsLedger` 与 `MatchCore` 从 `RaftPD::IdAllocator` 申请新号段续接全局单调的 `order_id` / `trade_id`，杜绝重启后 ID 归零触发幂等误杀；

   * `MatchCore` 读取各标的 `mc/snap/{symbol_id}/meta` 获取 `latest_snap_id` 与 `last_feed_seq_num`，加载对应世代活跃挂单、重放 `mc/wal/` 并续接 `feed_seq_num`；

   * `MatchCore::Egress` 向 `FeedHub` 发送 `SnapshotBegin -> L2LevelUpdate... -> SnapshotEnd` 帧，确保 `FeedHub::L2OrderBook` 与 `MatchCore` 盘口完全对齐。

4. **Stage 4：开启交易闸门**

   * 所有前置阶段 `latch` 归零后，打开 `OmsLedger` 外部接单入口，启动 `AShareReplayDriver` 或客户端接入。

当前实现使用可注入的三路存储健康探针并行完成 Stage 1，并在通过后分别验证
订单号和成交号段。OMS 状态由 `StateExporter` 一次性灌入 RiskGate；MatchCore
恢复结果通过 `TradingRuntime::CommitRecovery()` 安装。初始 L2 快照帧连续写入
FeedHub 镜像，Egress 从最后一个快照帧之后继续编号。任一阶段失败时
`RecoveryOrchestrator` 返回失败阶段，且 `TradingRuntime` 保持未运行状态。

F3.2 的一键联调入口通过 `run_full_trading_cluster.sh` 启动 3 节点 RaftPD、
3 节点 RaftKV、KV Agent 和 RaftProxy，再运行 `tradebridge_cluster`。该入口
使用真实存储健康探针和 RaftPD 号段完成启动，并以确定性内存账本执行 1 万笔
正常路径交易和 INV-1 至 INV-4 审计；故障注入留给 F3.3。

F3.3 入口 `run_full_cluster_chaos.sh` 使用真实 RaftProxy 事务工厂和持久化
OMS/MatchCore 状态执行两阶段演练。`TradingRuntime` 可按配置启用撮合 WAL 与
周期快照，停机时先排空分片再停止异步持久化线程。Stage 1 在交易到 50% 时
强杀 RaftKV Leader，等待新 Leader 后继续；完成多次快照、确认 WAL、OMS
回报和撮合成交量均已落账后强杀 TradeBridge。Stage 2 由新进程通过
`RecoveryOrchestrator` 恢复账户、订单簿、定序号和行情序号，再完成剩余订单。
终态执行 INV-1 至 INV-4 与 `EodReconciler`。脚本默认连续执行 3 轮，并为
每轮保存独立结果、日志和故障屏障。

## 4. 联合检验矩阵与三方不变量审计

### 4.1 必须 100% 满足的四大跨模块不变量

联合检验套件在每次压测或故障演练结束后，自动运行 `SystemInvariantAuditor`，逐项核验：

| 不变量编号 | 校验内容 | 跨模块核对公式 | 
| ----- | ----- | ----- | 
| **INV-1（全系统资金守恒）** | 无资金凭空产生或冻结泄漏 | `Σ(所有账户 available + frozen) + Σ(平台累计手续费) == Σ(所有账户初始入金)`，且 `RiskGate` 内存余额 == `OmsLedger` KV 权威余额 | 
| **INV-2（全系统持仓守恒）** | 无股票超卖或交割遗漏 | 对每个 `symbol_id`：`Σ(所有账户 available_qty + frozen_qty) == 初始总持仓`，且与 `OmsLedger` KV 持仓 100% 一致 | 
| **INV-3（盘口镜像一致）** | 行情无丢包、无串档 | `FeedHub::L2OrderBook` 的 Top-10 买卖档位价格与挂单总量 == `MatchCore::OrderBook` 内部快照 | 
| **INV-4（成交量三方一致）** | 清算与行情聚合零偏差 | `OmsLedger` KV 中 `oms/trd/` 累计成交量 == `FeedHub` 存入 `md/bar/` 的 K 线总成交量 == `MatchCore` 累计撮合成交量 | 

`SystemInvariantAuditor` 在 Runtime 停机排空后采集统一快照：RiskGate 账户、
OMS `oms/acct/` 与 `oms/trd/`、FeedHub/MatchCore Top-10 盘口，以及 Egress 到
OMS 回报入口和 FeedHub 成交帧的分标的成交量。INV-1 另外核对内存资金与 OMS
账本，INV-2 核对逐账户持仓，INV-3/4 按标的比较，避免全市场总量抵消掩盖局部
错账。

### 4.2 混沌故障与全链路测试场景

1. **场景 A（A 股日线全天仿真压测）**：从本地 DuckDB `md.daily_bar` 加载真实 A 股日线，为每个标的注入涨跌停价格笼子，跑通 10 万笔混合订单（Limit / Market / IOC / FOK / Cancel + 故意构造的自成交与超额买单），验证 INV-1 \~ INV-4 全部通过。

2. **场景 B（`KV-store` Leader 强杀）**：在 10 万笔交易进行到 50% 时对当前 `KV-store` Leader 执行 `kill -9`，验证 `RaftProxy` 事务自动重试成功、撮合热路径无卡顿、最终 INV-1 \~ INV-4 100% 成立。

3. **场景 C（交易进程崩溃重启恢复）**：交易中途触发 `MatchCore` 快照切换后强杀 `TradeBridge` 进程，通过 `RecoveryOrchestrator` 重启恢复后继续跑完剩余 5 万笔订单，验证无僵尸挂单、无重复清算、最终总账严丝合缝。

## 5. 工程目录结构与分阶段开发路线图

### 5.1 工程目录结构

```
tradebridge/
├── CMakeLists.txt           # Superbuild: 引入 trading_common + 4子模块 + RaftProxy客户端
├── trading_common/
│   ├── CMakeLists.txt       # INTERFACE 库
│   └── include/trading_common/
│       ├── types.h          # Price, Qty, OrderId, Side, OrderType
│       ├── fixed_point.h    # constexpr 定点数与 A 股涨跌停计算
│       └── events.h         # OrderCommand, RiskDecision, TradeEvent, MatchEvent, 48B MarketFeedFrame
├── include/tradebridge/
│   ├── runtime/             # trading_runtime.h, recovery_orchestrator.h
│   ├── replay/              # ashare_replay_driver.h
│   └── audit/               # system_invariant_auditor.h
├── src/
├── tests/
│   ├── e2e/                 # 全链路内存模式与真实 Raft 集群 E2E 测试
│   └── chaos/               # Leader kill-9 与交易节点重启恢复自动化测试
└── scripts/
    └── run_full_trading_cluster.sh  # 一键拉起 RaftPD(3) + KV-store(3) + RaftProxy + TradeBridge

```

### 5.2 分阶段开发路线图

| 阶段 | 里程碑名称 | 核心交付物 | 阶段验收标准 | 
| ----- | ----- | ----- | ----- | 
| M0 | `trading_common` 公共契约库 | `types.h`、`fixed_point.h`、`events.h`（含 48B `MarketFeedFrame`） | 所有结构体通过 `static_assert` 尺寸与平凡可拷贝检查，供四大模块率先依赖 | 
| M1 | `TradingRuntime` 内存总线组装 | MPSC/SPSC/SPMC 全链路接线、优雅停机（`std::stop_source`） | 内存 Mock KV 模式下四模块端到端跑通 1 万笔交易，TSan 零告警 | 
| M2 | `AShareReplayDriver` 与不变量审计 | A 股日线合成流生成器、`SystemInvariantAuditor`（INV-1\~4） | 10 万笔混合订单跑完后四项不变量 100% 通过 | 
| M3 | 对接现有 Raft 三件套与混沌恢复 | `RecoveryOrchestrator` + `run_full_trading_cluster.sh` + Leader `kill -9` 演练 | 真实 7 组件集群在 Leader 强杀与进程重启下，资金/持仓/盘口/K线三方零误差 | 
