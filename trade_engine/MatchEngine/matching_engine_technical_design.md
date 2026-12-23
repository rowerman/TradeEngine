# 基于无锁内存盘口与异步 KV 快照的核心撮合引擎技术设计文档（v2 架构对齐版）

## 1. 项目概述与设计目标

本项目旨在使用现代 C++（**C++20**）从零构建一个对标低延迟金融交易所核心架构的内存撮合引擎（**Limit Order Book & Matching Engine**，下文简称 **MatchCore**）。项目聚焦**零堆分配内存管理、无锁并发通信、缓存友好数据结构、定点数精确计算与事件溯源持久化**，并通过异步冷路径与现有的 `KV-store` / `RaftProxy` 联动，实现撮合状态的高可用快照与崩溃重放恢复。

### 1.1 核心能力清单

- **订单类型支持**：完整支持限价单（Limit）、市价单（Market）、立即成交否则取消（IOC）、全部成交或取消（FOK）及撤单（Cancel）指令。
- **撮合原则**：严格遵循**价格优先、时间优先（Price-Time Priority）**，支持多交易标的（Symbol）分片并行撮合。
- **确定性定点数价格**：依赖公共契约库 `trading_common`，内部统一采用 `int64_t` 定点数（缩放因子 `10000`）表示价格与数量，杜绝浮点精度漂移。
- **热路径零锁零分配**：撮合线程独占对应标的的盘口状态，使用 `std::pmr` 预分配对象池管理订单与价位节点，热路径零 `new`/`delete`、零系统调用。
- **标准化 L2 行情与双边成交事件**：撮合分片产出统一的双边 `TradeEvent` 与单边 `OrderEvent`（供 `RiskGate` 与 `OmsLedger` 结算），同时在 `Egress` 汇总线程输出严格全局连续编号的 48 字节 `MarketFeedFrame`（L2 档位变动 + 逐笔成交，直接对接 `FeedHub`）。
- **带快照世代号的异步 KV 持久化**：通过 SPSC 队列将定序委托流与带 `snap_id` 世代号的盘口快照异步写入 `KV-store`，彻底避免旧快照僵尸订单污染。

### 1.2 核心技术选型总览

| 架构层次 | 核心技术方案 | 关键设计考量 |
| :--- | :--- | :--- |
| 开发语言与构建 | C++20 + CMake + GoogleTest + `trading_common` | 实战 `std::pmr`、`Concepts`、`std::span`、`std::variant`、`std::jthread` |
| 并发与通信模型 | MPSC 入口汇聚 + 1 线程 1 分片 + SPSC 内部通道 | 解决上游按 `account_id` 多分片投递的 M:N 并发冲突；`alignas(64)` 防伪共享 |
| 内存管理层 | `std::pmr::unsynchronized_pool_resource` + 侵入式空闲链表 | 预分配订单对象池，保证热路径 $O(1)$ 确定性分配与释放 |
| 盘口数据结构 | 有序价位映射（支持平滑替换为扁平数组）+ 侵入式双向链表 | 价位内 FIFO 队列 $O(1)$ 插入/撤单，最优买卖价（BBO）$O(1)$ 访问 |
| 冷路径与持久化 | 异步 Snapshot 线程 + `KV-store` / `RaftProxy` 客户端 | 严格隔离热路径与网络 I/O；通过 `snap_id` 实现无僵尸挂单的原子快照切换 |

---

## 2. 整体分层架构与线程模型

### 2.1 系统分层架构与队列拓扑

为了彻底解决上游 `RiskGate`（按 `account_id` 分片，M 线程）与 `MatchCore`（按 `symbol_id` 分片，N 线程）之间的多对多并发冲突，以及下游 `FeedHub::GapDetector` 对全局连续序列号的要求，队列拓扑严格固定如下：

```text
+-------------------------------------------------------------------+
| 上游输入: OmsLedger (已完成风控预检与 KV 冻结落盘的协程线程) |
+-------------------------------------------------------------------+
 | OrderCommand (MPSC 队列 -> 汇聚至唯一 Sequencer)
 v
+-------------------------------------------------------------------+
| [Layer 1] 定序与分片路由层 (Sequencer - 单线程) |
| - 分配全局单调递增 seq_num，按 symbol_id % N 分发 |
+-------------------------------------------------------------------+
 | 1 对 N 独立 SPSCQueue<SequencedCommand>
 v
+-------------------------------------------------------------------+
| [Layer 2] 核心撮合分片 (MatchingShard 0..N-1 - Thread-per-Core) |
| - 独占 OrderBook + PMR 对象池；零锁执行撮合 |
| - 产出双边 TradeEvent / 单边 OrderEvent / L2 档位增量 |
+-------------------------------------------------------------------+
 | N 条独立 SPSC 队列 | N 条独立 SPSC 队列
 v v
+-----------------------------------+ +-----------------------------+
| [Layer 3] Egress 汇总线程 (单线程)| | [Layer 4] 异步快照与 WAL 线程|
| - 统一重编全局连续 feed_seq_num | | - 写 mc/wal/ 与带 snap_id 的 |
| - 输出 48B MarketFeedFrame->Feed | |   mc/snap/ 至 KV-store |
| - 输出 MatchEvent -> Risk & OMS | +-----------------------------+
+-----------------------------------+
```

### 2.2 多线程模型与序列号语义隔离

| 线程角色 | 线程数量 | 职责范围 | 序列号与同步语义 |
| :--- | :--- | :--- | :--- |
| Sequencer 线程 | 1 | 从 MPSC 队列消费 `RiskGate` 放行的 `OrderCommand`，赋全局 `seq_num` | 保证所有输入指令全序化，按 `symbol_id % N` 写入对应分片 SPSC 队列 |
| MatchingShard 线程 | N | 独占标的盘口内存，执行撮合，产出 `MatchEvent` 与 `L2LevelDelta` | 零锁独占；输出写入本分片独享的 Egress SPSC 与 Persist SPSC |
| Egress 汇总线程 | 1 | 轮询 N 个分片输出，为行情事件统一分配严格连续的 `feed_seq_num` | 彻底消除多分片乱序与一单多成交跳号问题，直接喂给 `FeedHub` |
| Snapshot & WAL 线程 | 1 | 消费定序日志与双缓冲盘口快照，批量写入 `KV-store` | `std::jthread` + `std::stop_token` 优雅停机 |

---

## 3. 核心数据结构与撮合算法设计

### 3.1 订单与价位数据结构（侵入式链表 + 对象池）

```cpp
namespace matchcore {

using trading::Price;
using trading::Qty;
using trading::OrderId;
using trading::AccountId;
using trading::SeqNum;
using trading::Side;

struct OrderNode {
  OrderId order_id{0};
  AccountId account_id{0};
  Price price{0};
  Qty leaves_qty{0};
  SeqNum seq_num{0};
  Side side{Side::kBuy};
  OrderNode* prev{nullptr};
  OrderNode* next{nullptr};
  struct PriceLevel* level{nullptr};
};

struct PriceLevel {
  Price price{0};
  Qty total_qty{0};
  uint32_t order_count{0};
  OrderNode* head{nullptr};
  OrderNode* tail{nullptr};
};

} // namespace matchcore
```

- **O(1) 撤单**：通过 `std::pmr::unordered_map<OrderId, OrderNode*>` 直接定位节点，经 `node->level` 更新价位 `total_qty` 与 `order_count`，从双向链表摘除；当 `order_count == 0` 时删除价位，并产出 `new_total_qty = 0` 的 `L2LevelDelta`。

### 3.2 订单指令分发与双边成交事件产出

- **输入统一为 `trading::OrderCommand`**（支持 `CmdType::kNewOrder` 与 `CmdType::kCancelOrder`，`order_id` 由 `OmsLedger` 提前全局分配并透传）。
- **单调 `trade_id` 号段**：启动时从 `RaftPD::IdAllocator` 预申请 `trade_id` 号段（热路径纯内存自增，重启自动切新号段），杜绝重启后 `trade_id` 归零导致 `OmsLedger` 幂等误杀。
- **成交事件统一为双边 `trading::TradeEvent`**：每次撮合成交产出 1 条包含 `trade_id`、`symbol_id`、`price`、`qty`、`aggressor_side`、`maker_order_id`、`maker_account_id`、`maker_leaves_qty`、`taker_order_id`、`taker_account_id`、`taker_leaves_qty` 的完整成交记录，下游 `RiskGate` 与 `OmsLedger` 无需二次拼接单边回报。
- **行情增量统一为 L2 档位聚合视图**：每次盘口某价位 `total_qty` 或 `order_count` 变化时，产出一条 `L2LevelDelta{symbol_id, side, price, new_total_qty, new_order_count}`；每次成交额外出一条 `TradeDelta{symbol_id, aggressor_side, price, qty}`。由 `Egress` 线程统一赋予连续 `feed_seq_num` 并封装为 48 字节 `trading::MarketFeedFrame`。

---

## 4. 异步 KV 联动与无僵尸挂单快照设计

### 4.1 KV-store 键空间编码设计（带 `snap_id` 世代号）

为彻底修复旧设计中“历史快照已撤挂单残留导致重启扫出僵尸订单”的缺陷，快照订单 Key 必须引入单调递增的快照世代号 `snap_id`：

| 数据类型 | Key 编码格式 | Value 内容 | 用途 |
| :--- | :--- | :--- | :--- |
| 盘口快照元信息 | `mc/snap/{symbol_id}/meta` | `latest_snap_id`, `last_seq_num`, `last_feed_seq_num`, `best_bid`, `best_ask` | 原子指向最新有效快照世代与定序位点 |
| 盘口活跃订单 | `mc/snap/{symbol_id}/{snap_id:012d}/ord/{seq_num:020d}` | 序列化 `OrderNode`（含 `order_id`, `account_id`, `price`, `leaves_qty`, `side`） | 仅属于该 `snap_id` 时刻的活跃挂单 |
| 增量定序日志 | `mc/wal/{symbol_id}/{seq_num:020d}` | `OrderCommand` 二进制载荷 | `last_seq_num` 之后的增量委托流 |

### 4.2 原子快照切换、旧快照清理与崩溃重放

1. **双缓冲快照导出**：每处理 `N` 条指令，撮合分片将活跃 `OrderNode` 列表拷贝至预分配缓冲区，附带新世代号 `snap_id = prev_snap_id + 1` 与当前 `last_seq_num` 推给 `SnapshotThread`。
2. **原子切换与垃圾回收**：`SnapshotThread` 先写完所有 `mc/snap/{symbol_id}/{snap_id:012d}/ord/...`，再更新 `mc/snap/{symbol_id}/meta`；切换成功后异步删除旧世代 `snap_id - 1` 下的键。
3. **重启恢复与初始化同步**：启动时先读 `meta` 得到 `latest_snap_id` 与 `last_seq_num`，严格按前缀 `mc/snap/{symbol_id}/{latest_snap_id:012d}/ord/` 扫描重建 `OrderBook`，再 Scan 重放 `mc/wal/{symbol_id}/{last_seq_num+1}` 之后的日志；恢复完成后向 `FeedHub` 发送 `SnapshotBegin / L2LevelUpdate / SnapshotEnd` 帧对齐初始盘口。

实现时 `MatchingShard` 先向 `SnapshotPersistenceSink` 投递 WAL，再处理命令；周期边界
使用两块 `OrderSnapshot` 缓冲区按 `seq_num` 导出活跃订单。`AsyncSnapshotWriter`
通过单消费者 MPSC 队列接收多个 shard 的工作并在独立线程写入。恢复后的
`SnapshotBegin / L2LevelUpdate / SnapshotEnd` 帧从快照元信息中的
`last_feed_seq_num + 1` 开始连续编号。

---

## 5. 核心 C++ 接口抽象与项目目录结构

### 5.1 工程目录结构

```text
matchcore/
├── CMakeLists.txt           # 依赖 trading_common；适配器可选依赖 RaftPD
├── include/matchcore/
│   ├── common/              # spsc_queue.h, mpsc_queue.h, timing.h
│   ├── book/                # order_node.h, price_level.h, order_book.h, pmr_pool.h
│   ├── engine/              # matching_shard.h, sequencer.h, egress_router.h, engine.h
│   ├── integration/         # raft_trade_id_adapter.h, raftkv_snapshot_kv_client.h
│   └── persist/             # kv_snapshot_store.h, recovery_loader.h
├── src/
└── tests/
    ├── unit/                # SPSC/MPSC、OrderBook 全规则、L2 增量正确性测试
    ├── integration/         # KV-store 带 snap_id 快照写入与崩溃恢复测试
    └── bench/               # 百万级订单吞吐与 P50/P99/P99.9 延迟压测
```

### 5.2 关键解耦接口

```cpp
namespace matchcore {

// 撮合输出接收器（Concepts 零虚函数约束）
template <typename T>
concept MatchOutputSink = requires(T sink, const trading::MatchEvent& ev,
                                   const trading::L2LevelDelta& l2) {
  { sink.OnMatchEvent(ev) } -> std::same_as<void>;
  { sink.OnL2Delta(l2) } -> std::same_as<void>;
};

// Egress 成交号段来源；生产实现适配 raftpd::IdAllocator::AllocateRange。
struct TradeIdRange {
  trading::TradeId first;
  trading::TradeId last;
};

class TradeIdRangeAllocator {
 public:
  virtual ~TradeIdRangeAllocator() = default;
  virtual bool Acquire(std::size_t min_count, TradeIdRange& output) = 0;
};

struct SnapshotMetadata {
  uint64_t latest_snap_id;
  trading::SeqNum last_seq_num;
  trading::SeqNum last_feed_seq_num;
  std::optional<trading::Price> best_bid;
  std::optional<trading::Price> best_ask;
};

struct OrderSnapshot {
  trading::SeqNum seq_num;
  trading::OrderId order_id;
  trading::AccountId account_id;
  trading::Price price;
  trading::Qty leaves_qty;
  trading::Side side;
};

struct JournalEntry {
  trading::SeqNum seq_num;
  std::vector<std::byte> command;
};

// 快照与日志持久化后端（生产接 KV-store/RaftProxy，单测用内存 Mock）
class SnapshotBackend {
 public:
  virtual ~SnapshotBackend() = default;
  virtual bool SaveSnapshot(uint32_t symbol_id, uint64_t snap_id,
                            trading::SeqNum seq_num,
                            trading::SeqNum feed_seq_num,
                            std::span<const OrderSnapshot> orders) = 0;
  virtual bool CleanupOldSnapshot(uint32_t symbol_id, uint64_t old_snap_id) = 0;
  virtual bool AppendJournal(uint32_t symbol_id, uint64_t seq_num,
                             std::span<const std::byte> cmd_bytes) = 0;
  virtual bool LoadLatest(uint32_t symbol_id, SnapshotMetadata* out_meta,
                          std::vector<OrderSnapshot>* out_orders,
                          std::vector<JournalEntry>* out_journal) = 0;
};

struct SnapshotRequest {
  trading::SymbolId symbol_id;
  uint64_t snap_id;
  trading::SeqNum last_seq_num;
  trading::SeqNum last_feed_seq_num;
  std::span<const OrderSnapshot> orders;
};

class SnapshotPersistenceSink {
 public:
  virtual bool PublishJournal(trading::SymbolId symbol_id,
                              trading::SeqNum seq_num,
                              const trading::OrderCommand& command) = 0;
  virtual bool PublishSnapshot(const SnapshotRequest& request) = 0;
};

} // namespace matchcore
```

---

## 6. 测试验证与分阶段开发路线图

### 6.1 核心正确性不变量

- **价格-时间优先**：同价位多单部分成交与中间撤单后，成交顺序与盘口总量精确守恒。
- **双边成交与 L2 增量一致**：每次成交后，`OrderBook` 内部 Top-N 档位与用 `L2LevelDelta` 从零回放重建的盘口 100% 相同。
- **无僵尸快照恢复**：第 1 次快照含挂单 A，随后撤掉 A 并挂入 B，执行第 2 次快照后 `kill -9` 重启，验证恢复后盘口只含 B、不含已撤的 A。

### 6.2 分阶段开发路线图

| 阶段 | 里程碑名称 | 核心交付物 | 阶段验收标准 |
| :--- | :--- | :--- | :--- |
| M1 | 并发队列与 PMR 对象池 | `alignas(64)` SPSC 队列、MPSC 入口队列、`std::pmr` 对象池 | 千万级消息并发零丢失，TSan 零告警，热路径零 `operator new` |
| M2 | `OrderBook` 与双边事件 | 侵入式价位链表、Limit/Market/IOC/FOK/Cancel、双边 `TradeEvent` 与 `L2LevelDelta` | 全套撮合规则单测与 L2 增量对拍 100% 一致 |
| M3 | 多分片、`Egress` 连续重编与外部适配 | `Sequencer` + N 个 `MatchingShard` + `EgressRouter` + `RaftPDTradeIdRangeAdapter` | 多分片高并发下 `feed_seq_num` 严格连续单调，RaftPD 号段续接无重复 |
| M4 | 带 `snap_id` 的 KV 持久化 | `SnapshotBackend` 对接 `KV-store`，实现世代快照、旧快照清理与崩溃重放 | 多次快照切换后强杀重启，盘口零僵尸单且 100% 还原 |
