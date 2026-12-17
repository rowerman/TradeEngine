# 核心交易系统 V2 演进架构技术设计文档（TradeEngine V2 Evolution）

## 1. 项目概述与设计目标

本设计文档面向已完成一期闭环联动的 **TradeEngine**（含 `MatchCore`、`RiskGate`、`OmsLedger`、`FeedHub`、`TradeBridge` 与 `trading_common`）及分布式存储底座（`KV-store`、`RaftPD`、`RaftProxy`），规划系统向**准生产级核心金融交易系统**演进的 V2 架构方案。

一期系统已实现单进程内存无锁链路、分布式强一致账本结算、A 股日线合成流驱动与跨模块不变量混沌审计；V2 演进的核心目标是在**不推翻现有模块、不引发跨阶段返工**的前提下，系统性地完成**契约冻结、全链路尾延迟建标、四大核心模块热路径瓶颈清零、完整交易日业务语义、跨进程低延迟定序事件总线与标准对外协议网关、以及复用 `RaftPD` 租约的撮合主备热切换**。

### 1.1 核心能力清单

- **公共契约冻结与传输边界抽象（Phase 0）**：在 `trading_common` 中一次性预留延迟时间戳、全局定序 `seq_no`、防脑裂 `term_epoch` 与时段扩展位，并抽象零开销 C++20 传输 Concept，确保后续 6 个批次严格解耦、ABI 零破坏。
- **全链路纳秒级尾延迟剖析与基线（批次 1）**：基于 `CLOCK_MONOTONIC_RAW` / `RDTSC` 与 `HdrHistogram` 统计各阶段 `P50 / P99 / P99.9 / P99.99` 尾延迟，结合 CPU 绑核（`sched_setaffinity`）与内存锁页（`mlockall`）建立可复现的性能回归基准。
- **四大核心模块热路径微架构性能优化（批次 2）**：基于实测基线，逐一消除一期代码审查暴露的微架构瓶颈——包括 `RiskGate` 静态流水线原地修改 `RiskDecision&`（39.067 ns/op → 1.638 ns/op）、热路径 `std::this_thread::yield()` 分级自旋退避、`OmsLedger` 协程去锁/去 `shared_ptr`/无锁回报队列、`FeedHub` 解码去 `std::function` 与 L2/K 线去锁及零堆分配、`MatchCore` 订单簿缓存局部性与快照毛刺缓解。
- **交易时段状态机与集合竞价撮合（批次 3）**：在 `MatchCore` 引入完整 A 股/港股交易日时段状态机（盘前、开盘集合竞价、连续竞价、休市、收盘集合竞价、闭市），实现最大成交量定价撮合算法，并在已定型的 `RiskGate` 零拷贝规则流水线上补齐价格笼子与异常撤单比风控。
- **SHM `mmap` 低延迟定序事件总线与确定性回放（批次 4）**：基于 POSIX `shm_open` + `mmap` 构建持久化 SPMC 环形日志，支持单进程极速模式（All-in-One）与多进程解耦模式（Bus-Driven）无侵入切换，同时提供主链路事件溯源与旁路异步 `RaftKV` 归档解耦，以及 100% 确定性日志回放与影子比对工具。
- **标准金融接入网关与 Drop Copy（批次 5）**：新增独立进程部署的异步二进制报盘网关（含 Logon/Heartbeat/ResendRequest 会话状态机与连接级限流）、Drop Copy 成交回报旁路抄送通道，以及 TCP Snapshot + UDP Multicast 增量行情发布网关，使外部客户端、策略引擎或监控看板可直接接入。
- **撮合主备热切换与防脑裂仲裁（批次 6）**：复用 `MatchCore` 纯内存确定性状态机特性与 `RaftPD` 的 `LeaseManager`，实现 Standby 节点实时消费定序总线热备盘口、主节点宕机亚秒级接管，并以单调递增 `term_epoch` 作为 Fencing Token 彻底杜绝脑裂双写。

### 1.2 核心技术选型总览

| 架构层次 | 核心技术方案 | 关键设计考量 |
| :--- | :--- | :--- |
| 契约与抽象层 | C++20 `Concept` + 缓存行对齐定长 POD + `static_assert` | 编译期零虚函数开销；提前冻结结构体大小与扩展槽位，消除跨批次返工 |
| 尾延迟剖析层 | `CLOCK_MONOTONIC_RAW` / `RDTSC` + `HdrHistogram` + `sched_setaffinity` + `mlockall` | 金融交易系统只关注尾延迟（P99.9/P99.99），先立性能尺子再做调优 |
| 微架构调优层 | 原地修改 `RiskDecision&` + `_mm_pause` 分级退避 + 预分配槽位表 + 模板内联 + `DoubleBuffer`/SeqLock | 消除热路径栈拷贝、堆分配、`std::function` 间接调用与内核态锁/futex 抖动 |
| 业务语义层 | `TradingSessionFSM` + 集合竞价最大成交量定价 + 价格笼子/撤单比 | 贴近真实交易所与极速柜台业务规则；高级条件单/拆单严格外挂不污染撮合热路径 |
| 跨进程事件总线 | POSIX `shm_open` + `mmap` 持久化 SPMC 环形日志（类 Chronicle Queue） | 保留模块内纯内存无锁队列，仅在服务边界引入定序持久化总线，支持确定性回放与热路径解耦 |
| 对外接入网关 | Linux `epoll` + 零拷贝定长二进制帧（类 OUCH/SBE）+ TCP 快照 / UDP 增量 | 协议编解码零堆分配；会话序号补齐保障断线不丢单；外接外部生态零侵入核心引擎 |
| 高可用容灾层 | 确定性状态机热备（Active-Standby）+ `RaftPD::LeaseManager` + Fencing Token | 将 RTO 从冷恢复（秒级/十秒级）压降至亚秒级，深度盘活现有分布式控制面底座 |

## 2. 架构演进讨论与核心设计权衡（复盘备忘）

本节完整沉淀本轮架构规划阶段的关键讨论、源码级瓶颈排查结论与设计取舍，作为后续编码推进与面试复盘的权威依据。

### 2.1 为什么采用“Phase 0 契约冻结 + 6 批次串行解耦”而非一次性合入？

如果将多个演进方向放到同一个更新批次同步开发，极易触发两类返工陷阱：

1. **二进制契约震荡（Struct Layout Churn）**：若先开发 SHM 总线或二进制网关，后续再往 `OrderCommand` / `MatchEvent` 里加延迟时间戳、集合竞价标志位或主备 `term_epoch`，会导致共享内存槽位、WAL 序列化格式和网络协议帧全部返工。
2. **传输与业务紧耦合**：若直接把 `TradeBridge` 的进程内队列硬编码进新模块，拆进程做事件总线或加 Standby 热备时将不得不重写核心调度循环。

**解耦策略**：先通过极轻量的 **Phase 0** 冻结 `trading_common` 结构体扩展字段并抽象传输 Concept，之后每个批次严格满足“单一职责、独立可测、不修改已验收批次的内部逻辑”。各批次之间的**硬依赖**与**正交可互换关系**如下：

| 批次 | 核心交付 | 硬前置依赖 | 与其他批次的解耦关系 |
| :--- | :--- | :--- | :--- |
| **Phase 0** | `trading_common` 契约冻结 + 传输 Concept 抽象 | 无 | 所有批次的不可变地基，必须最先完成 |
| **批次 1** | 全链路尾延迟剖析（HdrHistogram）+ 绑核基线 | Phase 0 | 独立；必须先于批次 2 完成，以产出调优前的 `Before` 性能基线 |
| **批次 2** | 四大核心模块热路径微架构性能优化 | 批次 1 | 建议在批次 3 之前完成，避免新风控规则和集合竞价因内部接口优化而返工 |
| **批次 3** | 交易时段 FSM + 集合竞价 + 风控增强 | Phase 0（建议批次 2 后） | 封闭在 `MatchCore`/`RiskGate` 内部，与批次 4 **完全正交、顺序可互换** |
| **批次 4** | SHM `mmap` 定序事件总线 + 确定性回放 | Phase 0 | 跨进程与回放枢纽，是批次 5 和批次 6 的硬前置 |
| **批次 5** | 二进制报盘网关 + 行情发布网关 + Drop Copy | 批次 4 | 纯外围独立进程，与批次 6 **完全正交、顺序可互换** |
| **批次 6** | Active-Standby 撮合热备（复用 `RaftPD` 租约） | 批次 4 | 纯复用定序总线与 `RaftPD`，与批次 5 **完全正交、顺序可互换** |

### 2.2 引入 SHM 定序事件总线后，原有模块内部的 SPSC / MPSC / SPMC 队列是否还有意义？

**完全有意义，且两者处于完全不同的架构层级，在真实交易系统中长期并存、不可互相替代：**

- **进程内微结构（Intra-Process，核间热路径）**：原有手写的纯内存无锁队列工作在单进程内绑定物理核的线程之间，走 CPU L1/L2/L3 Cache 缓存一致性协议，延迟在**几十纳秒级**，零系统调用、零落盘、零帧封装开销。
- **跨进程边界（Inter-Process，服务解耦总线）**：批次 4 的 SHM `mmap` 定序总线工作在独立进程边界上，延迟在**百纳秒至微秒级**，换取的是进程故障隔离、独立重启、全局定序落盘（确定性回放）以及外部新消费者的热插拔能力。

| 现有队列 | 所属位置 | 批次 4 后的去留与定位 |
| :--- | :--- | :--- |
| `MatchCore` 内部 SPSC | `Sequencer → MatchingShard → Egress` | **100% 保留**。撮合分片必须在单进程内绑核运行，SHM 总线只挂载在 `MatchCore` 的最外围入口与出口 |
| `RiskGate` 内部 MPSC | M 个 `RiskShard` 账户分片收件箱 | **100% 保留**。风控拆为独立进程后，内部仍靠 MPSC 做账户分片无锁分发 |
| `FeedHub` 内部 SPMC | `BroadcastRingBuffer` | **保留并复用思想**。进程内扇出 L2/K 线/归档依然最轻量；SHM SPMC 总线本质上是将其环形队列布局升级到 `mmap` 共享内存段 |
| `TradeBridge` 模块间胶水队列 | `OMS ↔ RiskGate`、`OMS → MatchCore`、`MatchCore → FeedHub` | **升级为双模可切换**。通过 Phase 0 的 Concept 支持编译期切换“All-in-One 单进程极速模式”与“Bus-Driven 多进程解耦模式” |

### 2.3 主链路低延迟与强一致持久化的权衡（Event Sourcing vs 同步 `RaftProxy` 事务）

一期联调中，`OmsLedger` 在风控通过后会同步执行一次 `RaftProxy` MVCC 事务落盘，成功后再将订单投递给 `MatchCore`。这种设计保证了极高的强一致性，但也把 Raft 网络 RTT（毫秒级）直接引入了交易热路径。

在批次 4 引入 SHM 持久化定序总线后，系统支持两种可配置持久化策略：
1. **强一致同步模式（Strong-Sync Mode，一期默认）**：主链路同步提交 `RaftProxy` MVCC 事务后再撮合，适用于清结算或资金划转场景。
2. **极速事件溯源模式（Fast-Journal Mode，批次 4 新增）**：主链路仅向本地 SHM `mmap` 定序日志顺序写入（微秒级），由纯内存状态机确定性推进风控、撮合与内存账本；`OmsLedger` 启动旁路异步持久化线程消费定序日志，批量通过 `RaftProxy` 写入 `KV-store` 归档。配合批次 6 的热备复制，可在保证 RPO 趋近于零的同时将端到端延迟压降至微秒级。

### 2.4 为什么高级订单与策略逻辑必须外挂于网关而非侵入 `MatchCore`

真实交易所的撮合核心（`MatchCore`）必须保持极致的简单、确定性与无外部 I/O 依赖。因此，诸如**止损单/条件单（Stop / Stop-Limit）、时间加权拆单（TWAP/VWAP）、做市报价策略**等扩展功能，绝不应塞入 `MatchCore` 的撮合循环，而应作为外部独立服务订阅行情网关并在触发条件后经报盘网关下发普通限价/市价单。

### 2.5 现有四大模块热路径瓶颈排查与优化阶段落位分析

对一期四大核心模块源码的逐文件审查共定位出 **7 处高价值微架构瓶颈**：

| 模块 | 已定位的源码级瓶颈 | 所在文件 | 性能影响 |
| :--- | :--- | :--- | :--- |
| **RiskGate** | `RiskPipeline::Evaluate` 每条规则按值返回 56B `RiskDecision` 触发栈拷贝与寄存器溢出 | `riskgate/rules/concepts.h`, `pipeline.h`, 4 条规则头文件 | 实测静态流水线 39.067 ns/op，反而比虚函数 11.897 ns/op 慢 3.28 倍 |
| **RiskGate & MatchCore** | 热路径队列空/满时直接调用 `std::this_thread::yield()` | `risk_shard.h`, `sequencer.h`, `matching_shard.h` | 触发内核态 `sched_yield()` 上下文切换，破坏 L1/L2 Cache 局部性并拉高 P99.9 |
| **MatchCore** | `OrderBook` 使用红黑树 `std::pmr::map` + `std::pmr::unordered_map`；`ProcessOne()` 内同步执行 `CaptureSnapshots()` | `order_book.h`, `matching_shard.h` | 树节点指针跳跃带来 Cache Miss；周期快照遍历活跃挂单在主线程制造 P99.99 毛刺 |
| **OmsLedger** | `PendingRiskTable` / `RiskAwaiter` 每笔订单堆分配 `std::shared_ptr<PendingEntry>` + `std::function` + 全局 `std::mutex` + `std::unordered_map` | `risk_awaiter.h`, `risk_awaiter.cc` | 协程异步入口每次下单产生多次堆分配、原子引用计数与锁竞争 |
| **OmsLedger** | `ReportDispatcher` 使用 `std::mutex + std::condition_variable` 阻塞队列 | `report_dispatcher.cc` | 每次回报入队/出队均需加锁并触发 `notify_one()` futex 系统调用 |
| **FeedHub** | `DecodeBatch` 使用 `std::function` 回调阻止编译器内联 | `protocol/decoder.h` | 逐帧解码产生间接调用开销，无法与调用方 lambda 静态内联 |
| **FeedHub** | `L2OrderBook::ApplyDelta` 每次增量加 `std::shared_mutex` 独占锁且无条件全量重建 `top_snapshot_`；`BarAggregator` 单线程热路径加 `std::mutex` 且频繁构造 `std::vector` | `l2_order_book.h/.cc`, `bar_aggregator.h/.cc` | 盘口非 Top-10 档位变化也触发全量拷贝；行情扇出链路存在多余锁竞争与堆分配 |

**这些优化是否会影响后续阶段？为什么要插在批次 1 与原批次 2 之间作为“新批次 2”？**
1. **不会破坏后续阶段，反而直接避免返工**：这些优化全部属于**模块内部微架构改进**，严格遵守 Phase 0 冻结的 `trading_common` 与传输 Concept 契约。更重要的是，如果先写原批次 2 的新风控规则（`PriceCageRule`、`CancelRatioRule`）再改 `RiskRule` Concept 签名，新规则会立刻返工；同样，先定型 `OrderBook` 底层容器遍历接口，再写 `CallAuctionEngine` 就能一次成型。
2. **紧跟批次 1（尾延迟基线）可产出硬核量化对比**：先由批次 1 建立优化前的全链路 P50/P99/P99.9/P99.99 基线，紧接着在批次 2 完成上述 7 项调优，立刻就能产出“优化前 vs 优化后”的真实压测数据报告，且保证后续接入 SHM 总线（批次 4）和网关（批次 5）时，不会把旧模块内部的锁和堆分配毛刺误判为总线或网络延迟。
3. **快照毛刺与批次 6 的自然衔接**：批次 2 先对 `MatchCore` 快照做轻量级缓解（如分片异步拷贝或降低阻塞），到批次 6 落地 Active-Standby 后，可将全量周期快照彻底卸载至 Standby 节点执行。

## 3. 整体分层架构与双模部署拓扑

### 3.1 V2 端到端系统分层拓扑

```text
+-------------------------------------------------------------------------+
| 外部生态层 (Python/C++ 量化策略、做市模拟器、外挂条件单引擎、监控看板)   |
+-------------------------------------------------------------------------+
          | Binary/FIX TCP (报盘/回报)             ^ TCP Snapshot + UDP 增量
          v                                        |
+---------------------------+            +--------------------------------+
| [批次5] OrderEntryGateway |            | [批次5] MarketDataGateway      |
| - epoll + 零拷贝编解码     |            | - 全量快照服务 + 组播增量分发   |
| - Session FSM / 限流      |            | - Gap Fill 补包服务            |
| - Drop Copy 旁路抄送      |            +--------------------------------+
+---------------------------+                            ^
          |                                              |
          v  (SHM mmap 定序总线: topic/ord_in)            | (topic/md_out)
+=========================================================================+
|     [批次4] Sequenced Event Bus (POSIX shm_open + mmap 持久化环形日志)    |
|     - 全局单调 seq_no / term_epoch 封装    - 确定性回放 & 影子比对数据源  |
+=========================================================================+
      |               |                           |                 |
      v               v                           v                 v
+-----------+   +-----------+   +---------------------------+   +---------+
| OmsLedger |   | RiskGate  |   |   MatchCore [批次2+3+6]   |   | FeedHub |
| (去锁协程  |   | (原地修改 |   | - 扁平/热区OrderBook优化  |   | (模板解码|
|  + 无锁回报|   |  Pipeline |   | - Session FSM + 集合竞价  |   |  + 无锁 |
|  + 异步落盘|   |  + 笼子)  |   | - Active / Standby 热备   |   |  L2/K线)|
+-----------+   +-----------+   +---------------------------+   +---------+
      |                                 ^   (Lease + Fencing Token)  |
      | (同步MVCC / 旁路异步批量写)       |                            |
      v                                 v                            v
+-------------------------------------------------------------------------+
| 现有分布式基础设施底座: RaftProxy (MVCC) + RaftPD (Lease/TSO) + KV-store |
+-------------------------------------------------------------------------+
      ^
      |  [批次1] 全链路 LatencyTracker (RDTSC + HdrHistogram + 旁路 Metrics)
```

### 3.2 Phase 0 契约冻结与零开销传输 Concept 设计

率先更新 `trading_common/include/trading_common/events.h` 与新增 `channel_concepts.h`，通过固定宽度预留字段与 `static_assert` 锁死二进制布局：

```cpp
namespace trading {

// 阶段打点与定序元数据（嵌入核心指令与回报结构体）
struct alignas(64) TraceAndOrderMeta {
    uint64_t seq_no{0};         // 批次4：全局定序总线单调序号
    uint64_t term_epoch{0};     // 批次6：RaftPD 租约任期（Fencing Token）
    uint64_t ts_ingress_ns{0};  // 批次1：网关/入口时间戳
    uint64_t ts_risk_ns{0};     // 批次1：风控完成时间戳
    uint64_t ts_match_ns{0};    // 批次1：撮合完成时间戳
    uint64_t ts_egress_ns{0};   // 批次1：回报发出时间戳
    uint16_t event_type{0};     // 批次3：区分连续竞价/集合竞价/时段切换事件
    uint8_t  session_phase{0};  // 批次3：当前交易时段枚举
    uint8_t  flags{0};          // 扩展标志位（如 Fast-Journal / DropCopy 标记）
    uint8_t  reserved[12]{};    // 预留填充至 64B 整数倍
};

static_assert(sizeof(TraceAndOrderMeta) == 64);
static_assert(std::is_trivially_copyable_v<TraceAndOrderMeta>);

// 零开销传输边界 Concept（隔离进程内无锁队列与 SHM 跨进程总线）
template <typename Ch, typename T>
concept OrderInputChannel = requires(Ch& ch, T& out) {
    { ch.TryPop(out) } -> std::convertible_to<bool>;
};

template <typename Ch, typename T>
concept EventOutputChannel = requires(Ch& ch, const T& item) {
    { ch.TryPush(item) } -> std::convertible_to<bool>;
};

} // namespace trading
```

## 4. 分批次核心机制设计

### 4.1 批次 1：全链路纳秒级尾延迟剖析与系统调优（Latency Telemetry）

- **低开销时间戳采集**：默认采用 `clock_gettime(CLOCK_MONOTONIC_RAW)`（Linux vDSO，约 15–20ns），同时支持编译期宏切换 x86 `RDTSC`（配合启动期 TSC 频率校准，约 5–8ns）。
- **分位数直方图（`HdrHistogram`）**：预分配对数分桶数组，零堆分配统计 `T_risk`、`T_match`、`T_e2e` 的 `P50 / P90 / P99 / P99.9 / P99.99 / Max`。
- **系统级确定性调优**：封装 `PinCurrentThread(int core_id)`（`pthread_setaffinity_np`）与 `LockProcessMemory()`（`mlockall`），通过自动化脚本留存优化前的 `Baseline` 报告。

### 4.2 批次 2：四大核心模块热路径微架构性能优化（Hot-Path Optimization）

1. **`RiskGate` 静态流水线原地修改（实测提速 23.8 倍）**：
   - 将 `RiskRule` Concept 的 `Check` 签名改为接受 `trading::RiskDecision& decision` 并返回 `bool`（`true` 放行，`false` 拒绝），新增 `RejectInPlace(decision, reason)`。
   - `RiskPipeline::Evaluate` 仅在入口构造 1 次 `RiskDecision`，通过折叠表达式 `(rule.Check(request, context, config, result) && ...)` 短路串联，彻底消除 4 次 56 字节结构体栈拷贝与寄存器溢出（39.067 ns/op → 1.638 ns/op，反超虚函数版 11.329 ns/op 达 6.92 倍）。
2. **统一分级自旋退避策略（`SpinWaitPolicy`）**：
   - 替换 `Sequencer`、`MatchingShard`、`RiskShard` 热路径中的 `std::this_thread::yield()`。
   - 绑核极速模式采用纯 `_mm_pause()`（ARM64 对应 `yield` 指令）忙等；非绑核/测试模式采用“先 `_mm_pause()` N 次 → 再 `std::this_thread::yield()`”的分级退避，兼顾低尾延迟与 CPU 占用。
3. **`OmsLedger` 协程入口与回报队列去锁化**：
   - **消除 `PendingRiskTable` 锁与 `shared_ptr`**：用固定容量预分配槽位表（按 `req_id` 低位直接索引或分片无锁数组）替换 `std::mutex + std::unordered_map<uint64_t, std::shared_ptr<PendingEntry>>`；`RiskAwaiter` 的 `Submit` 回调改为模板参数或轻量函数指针消除 `std::function` 开销，协程恢复由单线程 `CallbackLoop` 消费无锁队列完成。
   - **替换 `ReportDispatcher` 阻塞队列**：用无锁 SPSC/MPSC 环形队列替换 `std::mutex + std::condition_variable`，消除每次回报分发的内核 futex 系统调用。
4. **`FeedHub` 解码内联、L2 无锁读与 K 线零堆分配**：
   - `DecodeBatch` 将 `std::function<void(const RawTickWire&)>` 重构为 `template <std::invocable<const RawTickWire&> OnMsg>`，实现逐帧解码 100% 内联。
   - `L2OrderBook` 引入 `DoubleBuffer<L2Snapshot>`（或 SeqLock）替换 `std::shared_mutex`，读端无锁获取 BBO/Top-N；`ApplyDelta` 增加 Top-N 价格边界判断，仅当变动价位进入 Top-10 时才刷新快照，避免深度档位抖动触发全量拷贝。
   - `BarAggregator` 改用栈上定长 `std::array<OhlcvBar, kMaxPeriods>` 替代 `std::vector`，并用 `DoubleBuffer` 管理观察者列表以移除单线程 `OnTrade` 热路径的 `std::mutex`。
5. **`MatchCore` 订单簿热区局部性与快照毛刺缓解**：
   - `OrderBook` 默认使用连续稳定槽位和紧凑价格索引组成的扁平有序档位表，并保留 `PriceLevelLayout::kSparseOrdered` 对照实现；活动订单改用固定容量开放寻址哈希表，删除时回移探测链，热路径不分配堆内存。
   - 周期快照先为所有订单簿记录统一命令位点，再按每步 256 条订单、最多 8 个订单簿分批导出；快照期间的订单修改或删除会冻结触发位点版本，完成后的分块容器直接移交给异步持久化写入器。
   - 批次 6 仍可增加“由 Standby 承担全量快照”的开关，本阶段未越过该功能边界。

### 4.3 批次 3：交易时段状态机、集合竞价与风控增强（Session FSM & Call Auction）

- **交易时段状态机（`TradingSessionFSM`）**：维护 `kPreOpen → kOpeningAuction → kContinuous → kBreak → kClosingAuction → kClosed` 的单向相邻迁移；盘前和两类集合竞价只允许限价单，连续竞价允许全部订单类型，休市和闭市拒绝新单，只有盘前与连续竞价允许撤单。合法迁移生成公共 `SessionTransitionEvent`，携带前后状态、定序号、时间戳和 `meta`，同步广播给当前监听器。
- **集合竞价撮合算法（`CallAuctionEngine`）**：集合竞价阶段通过只挂不撮入口接收带全局序号的限价单；以盘口实际限价为候选价，按“最大成交量 → 最小未成交量 → 最接近参考价”选择平衡价，前三项仍并列时选择较低价格。撮合时买卖双方分别按价格优先、时间优先配对，所有成交统一使用平衡价；逐笔成交前先发布双方 L2 增量，未成交和部分成交订单保留原节点、原定序直接进入连续竞价。
- **风控规则扩展**：直接基于批次 2 定型后的零拷贝 `RiskRule` Concept，在 `RiskPipeline` 中新增 `PriceCageRule` 与 `CancelRatioRule`。价格笼子使用配置快照中的标的昨收价和全局比例（默认 200 BPS），以 `__int128` 做闭区间精确整数比较；撤单比复用账户滑动窗口，将本次撤单计入后按最小样本和 BPS 阈值判断。两条规则通过时不写入 `RiskDecision`，并接入 `RiskShard` 静态规则链。
- **完整交易日联调（`AShareReplayDriver`）**：通过 `TradingRuntime` 控制接口按相邻顺序驱动六个交易时段；时段切换与集合竞价控制命令复用 Sequencer 定序通道，MatchingShard 根据当前时段执行只挂不撮、连续撮合或统一价批量撮合。开盘与收盘竞价分别以日线 Open、Close 为参考价，结束后停机采账，由 `SystemInvariantAuditor` 校验资金、盘口和成交/K 线成交量一致性。

### 4.4 批次 4：基于 SHM `mmap` 的低延迟定序事件总线与确定性回放（Sequenced Event Bus）

- **共享内存环形日志（`ShmJournal`）**：由 4KB 控制头（`magic`、`version`、`slot_size`、`capacity`、`alignas(64) write_seq`、`active_epoch`）+ 2 的幂次缓存行对齐槽位数组构成；每个槽位以独立 64B 提交行保存 `commit_seq`，负载从下一缓存行开始并按 64 位原子字写入。创建端以独占方式初始化并在最后发布魔数，读写打开端校验格式与文件大小后，只沿控制头之后的连续提交序号恢复 `write_seq`。写端写负载后 `release` 提交 `commit_seq`，读端 `acquire` 校验并检测 `kOverrun`。
- **单写多读通道（`ShmPublisher` / `ShmSubscriber`）**：发布端先失效目标槽位提交序号，再跨序号屏障原子写入负载，最后以 `release` 提交槽位和控制头；订阅端独立保存游标，在负载读取前后以 `acquire` 二次校验同一提交序号，分别返回 `kOk`、`kEmpty` 或 `kOverrun`。`TryPush` 与 `TryPop` 结构化满足 Phase 0 `EventOutputChannel`、`OrderInputChannel`；容量不足时由使用方按读取进度背压，不在共享控制头维护消费者表。
- **双模无缝切换**：`TradeBridge::TradingRuntime` 通过模板参数在编译期切换 `TransportTag::InProc` 与 `TransportTag::ShmBus`，四大核心业务模块代码零修改。
- **主链路事件溯源与旁路异步落盘（`Fast-Journal`）**：新单风控通过后，Strong-Sync 继续同步等待 `OrderWorkingStore::CommitWorking()`；Fast-Journal 则把可平凡复制的 `WorkingOrderCommit` 写入 SHM 定序日志、登记 OMS 内存订单后立即投递撮合。`AsyncPersistenceWorker` 用独立 `ShmSubscriber` 游标批量读取日志，仅在 `OrderWorkingStore::CommitWorkingBatch()` 成功后推进持久化序号；失败批次保留在内存重试，日志覆盖或重试耗尽标记失败且不能报告落盘完成。`LedgerWorkingOrderStore` 在一个 RaftProxy MVCC 事务中原子冻结一批订单的资金或持仓，并以 `order_id` 幂等跳过已落盘订单。运行时提供 `WaitForPersistence()` 与异步追加、批量、失败统计，停机时先排空日志再停止下游线程。
- **确定性回放工具**：由 F4.4 提供 `DeterministicReplayer` 离线只读 `mmap` 历史 `ord_in` 日志。固定布局记录保存 `OrderCommand` 与独立 `seq_num`，读取时校验保留窗口、连续序号和可选槽位序号；`ReplayEngine` 抽象负责驱动新老撮合实现，`BookReplayEngine` 适配真实 `OrderBook`。影子模式用两个独立引擎实例逐条比较全部 `MatchEvent` / L2 字段，结束后比较完整 L2 盘口快照，并生产输入、输出和快照三个语义摘要。`event_bus_replayer` 只读打开日志并按上述流程运行，差异结果定位到首个 `seq_no` 和输出下标，不修改共享内存控制头或业务账本。

### 4.5 批次 5：二进制报盘网关、行情发布网关与 Drop Copy（External Gateways）

- **报盘网关（`OrderEntryGateway`）**：基于 `epoll` 管理 TCP 连接，使用 `std::span` + `std::bit_cast` 零拷贝编解码定长二进制协议；实现 `Logon / Heartbeat / TestRequest / ResendRequest` 会话状态机、连接级令牌桶限流与 `DropCopyTap` 成交回报旁路抄送。
- **行情发布网关（`MarketDataGateway`）**：订阅 `FeedHub` 总线，提供 **UDP Multicast 增量广播** + **TCP Snapshot & GapFill 补包服务**，并配套 Python/C++ 外部客户端与外挂条件单引擎 Demo 验证生态扩展能力。
- **F5.1 线协议细节**：报盘与行情共用 24 字节大端帧头（独立 Magic、版本、类型、标志、固定负载长度、64 位序号、CRC32 和保留字段），消息负载按类型保持固定长度。报盘定义 Logon、Heartbeat、TestRequest、ResendRequest、NewOrder、CancelOrder、ExecReport、Reject；行情定义 SnapshotBegin、SnapshotLevel、SnapshotEnd、LevelDelta、Trade、Heartbeat。编解码通过打包 `Wire` 结构、`std::bit_cast` 和字段级大端转换避免未对齐访问；CRC32 对校验字段置零后的完整帧计算。流式解码在输入不足时返回 `kNeedMoreData` 且不消费字节，粘包只消费当前帧；非法 Magic、版本、类型、容量、校验和或枚举字段立即拒绝，调用方保留输入并关闭连接，不在无状态解码器中缓存或猜测帧边界。
- **F5.2 报盘网关细节**：`OrderEntryGateway` 以单线程非阻塞 `epoll` 管理监听与连接读写，输入缓冲区循环调用 F5.1 解码器处理半包和粘包，输出缓冲区部分写后保留剩余字节并订阅 `EPOLLOUT`。`SessionFSM` 以 `session_id` 独立于 socket 保存，首条 `Logon` 占用输入序号 1，之后客户端请求严格递增；低于下一序号的请求在转换和提交前判定为重复，高于下一序号判定为缺口并断连。合法 `NewOrder`、`CancelOrder` 经字段与鉴权账户检查后转换为 `OrderCommand`，由部署入口直接调用 `ShmPublisher<OrderCommand>::TryPush` 写入 `ord_in`。服务端输出独立递增序号并进入有界会话缓存，登录确认、心跳测试响应、`ExecReport` 和 `Reject` 均可通过 `ResendRequest` 按闭区间原序号补发；断线重连鉴权成功后替换 socket 绑定而不清空会话序号与缓存。异步回报经线程安全队列和 `eventfd` 投递到网络线程，避免跨线程修改连接与缓存状态。
- **F5.3 限流与 Drop Copy 细节**：每个逻辑 `SessionFSM` 持有独立单线程令牌桶，使用整数纳令牌累计补充量；只有通过鉴权、输入序号和字段校验的合法新单、撤单才扣令牌，余额不足时生成 `Reject(kRateLimited)` 并进入现有输出缓存，拒绝不进入 `ord_in` 且不关闭连接。心跳、测试、重传和重复请求不消耗订单令牌，令牌状态跨 TCP 重连保留。`DropCopyTap` 由独立线程通过回报通道驱动，生产总线为它提供独立 `ShmSubscriber` 游标，不消费 OMS 的 `ReportDispatcher` 入口；对支持 `TryRead` 的通道保留 `kSourceOverrun` 来源状态，避免把共享内存覆盖误报为空。每条记录附加确认后递增的抄送序号并完整保存 Ack、Trade、Canceled、Rejected 事件；审计端返回背压时保留当前记录和序号，不继续读取后续消息。成交事件与 `oms::TradeRecord` 的成交号、标的、maker/taker 身份、买卖账户、价格、数量和时间戳逐字段一致，派生手续费仍由 OmsLedger 计算。
- **F5.4 行情发布细节**：`MarketDataGateway` 以单线程 `epoll` 事件循环轮询 FeedHub 广播游标，快照批次只在完整 `SnapshotEnd` 后替换对应标的盘口，普通 L2 更新和成交由网关分配独立连续外部 `feed_seq`。每条增量先进入按序号索引的有界历史，再通过配置接口组播；发送失败保留历史供 TCP 补发。TCP 固定 32 字节请求区分 Top-10 全量快照与 `[from_seq, to_seq]` 闭区间补包，快照携带生成时的增量水位和按 48 字节网络负载顺序计算的档位 CRC32，补包按原序号返回原消息。来源断号或覆盖会清空不可信盘口，后续只以完整来源快照恢复快照服务，不用残缺盘口伪装空盘口。

### 4.6 批次 6：撮合主备热切换与 `RaftPD` 防脑裂仲裁（Active-Standby HA）

- **租约仲裁与 Fencing Token**：对接 `RaftPD` 的 `LeaseManager` RPC，主备抢占与续约获得全局单调递增的 `term_epoch`。
- **确定性热备（`StandbyRunner`）**：Active 与 Standby 并行消费 `ord_in` 定序总线维持同构内存盘口，Standby 默认静默出盘（Silent Egress）并可接管周期全量快照；主节点失联后备节点凭 `new_epoch` 亚秒级打开出盘闸门。
- **下游防脑裂拦截（`EpochFence`）**：`OmsLedger` 与 `FeedHub` 入口校验 `term_epoch < max_seen_epoch`，100% 丢弃旧主残留僵尸报文。

## 5. 工程目录结构与分阶段演进路线

### 5.1 演进后的仓库目录规划

```text
TradeEngine/
├── trading_common/
│   └── include/trading_common/
│       ├── types.h                  # [Phase 0] 预留 TraceAndOrderMeta 与枚举
│       ├── events.h                 # [Phase 0] 锁死 64B 对齐的指令/回报/行情契约
│       ├── fixed_point.h
│       ├── daily_bar_source.h
│       ├── channel_concepts.h       # [Phase 0] OrderInputChannel / EventOutputChannel
│       ├── inproc_channel_adapter.h # [Phase 0] 现有无锁队列 Concept 适配器
│       └── spin_wait.h              # [批次 2] 分级自旋退避策略
├── telemetry/                       # [批次 1] 独立尾延迟剖析与系统调优库
│   ├── include/telemetry/           # clock.h, latency_tracker.h, hdr_histogram.h, thread_affinity.h
│   ├── src/
│   └── tests/
├── event_bus/                       # [批次 4] 独立 SHM mmap 定序总线与回放工具
│   ├── include/event_bus/           # shm_layout.h, shm_journal.h, shm_channel.h, replayer.h
│   ├── src/
│   └── tests/
├── gateway/                         # [批次 5] 独立报盘网关、行情网关与 Drop Copy
│   ├── include/gateway/
│   │   ├── protocol/                # order_wire.h, md_wire.h
│   │   ├── order/                   # session_fsm.h, order_gateway.h, rate_limiter.h, drop_copy_tap.h
│   │   └── market/                  # md_gateway.h, snapshot_server.h
│   ├── src/
│   ├── scripts/                     # mock_client.py, stop_order_bot.py
│   └── tests/
├── MatchEngine/                     # [批次 2+3+6] 热区 OrderBook、session/, auction/, ha/
├── PretradeRisk/                    # [批次 2+3] 原地修改 Pipeline、price_cage_rule.h, cancel_ratio_rule.h
├── OmsLedger/                       # [批次 2+4+6] 去锁协程表、无锁 ReportDispatcher、async_persistence、epoch_fence
├── FeedHub/                         # [批次 2] 模板解码、DoubleBuffer L2、零堆分配 BarAggregator
└── bridge/                          # 统一编排双模启动、Before/After 压测与主备混沌验收
```

### 5.2 分阶段开发路线图与验收标准

| 阶段 | 里程碑名称 | 核心交付物 | 阶段验收标准 |
| :--- | :--- | :--- | :--- |
| **M0** | 契约冻结与传输抽象 | `trading_common` 扩展布局、`channel_concepts.h`、双模编译开关 | 现有全部单元与集成测试 100% 回归通过，ASan/TSan 零新增告警 |
| **M1** | 尾延迟剖析与性能基线 | `LatencyTracker`、`HdrHistogram`、绑核/锁页工具、基线压测脚本 | 产出优化前全链路 P50–P99.99 基线报告，验证绑核锁页收敛效果 |
| **M2** | 四大模块热路径调优 | `RiskPipeline` 原地修改、分级退避、OMS 去锁、FeedHub 去锁/内联、OrderBook 优化 | `RiskPipeline` 降至 ~1.6 ns/op；全链路 P99/P99.9 较 M1 基线显著下降且全部旧单测零回归 |
| **M3** | 交易时段与集合竞价 | `TradingSessionFSM`、`CallAuctionEngine`、价格笼子与撤单比风控 | 覆盖完整 A 股交易日生命周期，集合竞价定价与三方不变量 100% 精确 |
| **M4** | SHM 定序总线与确定性回放 | `ShmJournal`、`ShmChannel`、旁路异步持久化模式、`DeterministicReplayer` | 多进程总线吞吐与延迟达标；回放离线日志与在线产出逐笔 100% 一致 |
| **M5** | 报盘/行情网关与 Drop Copy | `OrderEntryGateway`、`MarketDataGateway`、`DropCopyTap`、外部客户端脚本 | 外部脚本断线重连 `ResendRequest` 零丢单；行情快照+增量重建盘口零偏差 |
| **M6** | 撮合主备热切换（HA） | `LeaderLeaseClient`、`StandbyRunner`、`EpochFence`、主备混沌测试 | 压测期 `kill -9` 主撮合进程，备机亚秒级接管，旧主僵尸报文 100% 被拦截 |
