# 基于零拷贝视图与并发广播的行情解码与 K 线聚合器技术设计文档

## 1. 项目概述与设计目标

本项目旨在使用现代 C++（**C++20**）从零构建一个高吞吐、低延迟的二进制行情解码与聚合分发器（**Market Data Feed Handler & Bar Aggregator**，下文简称 **FeedHub**）。项目聚焦**零拷贝二进制协议解析（`std::span` + `std::bit_cast`）、编译期字节序与校验（`constexpr`）、1 写多读无锁广播、以及 C++20 `std::ranges` 实时 K 线（OHLCV）聚合流水线**，并将聚合后的历史 K 线、逐笔成交、定时 L2 盘口切片与序列号断点持久化至 `KV-store`，支持高效前缀 `Scan` 回测查询。

### 1.1 核心能力清单

- **定长二进制行情解码**：支持类 SBE / NASDAQ ITCH 风格的紧凑二进制行情帧（AddOrder / ModifyOrder / CancelOrder / TradeTick），全程基于 `std::span<const std::byte>` 零拷贝解析，不产生临时 `std::string`。
- **序列号检查与乱序/丢包恢复**：严格追踪行情流 `seq_num`，自动检测丢包缺口（Gap Detection）或内部慢消费覆写（Overrun），并在不修改 `MatchCore` 架构的前提下，基于 `KV-store` 中的 `MatchCore` 快照与定序 WAL 实现各下游消费者的无损状态追平。
- **L2 盘口重建、实时 BBO 推送与切片落盘**：在本地维护精简 L2 档位镜像，微秒级计算最优买卖价（BBO）、盘口深度与买卖不平衡度指标，同时对外暴露实时只读快照接口（供策略/风控直连）并按固定时间切片（如 500ms / 1s）采样输出给存储层归档。
- **多周期 K 线（OHLCV）聚合**：基于 `std::chrono` 时间对齐与 C++20 `std::ranges` 视图流水线，实时合成 `1s / 1m / 5m / 1d` 多周期 K 线与成交量加权均价（VWAP），支持策略引擎直接订阅实时闭合回调并同步落盘。
- **KV-store 历史行情归档与 DuckDB A 股日线导入**：将聚合后的 K 线、L2 盘口切片与逐笔成交批量写入 `KV-store`，同时对接本地量化项目的 **DuckDB A 股日线数据库读取接口**，提供批量导入工具与 `Scan` 聚合一致性对拍验证。
- **MatchCore Egress 接入适配**：实现 `MarketFeedSink` 适配器，把 `trading::MarketFeedFrame` 复制到 FeedHub 有界入口队列，保持行情序号和帧语义后接入统一解码/广播流水线。

### 1.2 核心技术选型总览

| 架构层次 | 核心技术方案 | 关键设计考量 |
| :--- | :--- | :--- |
| 开发语言与构建 | C++20 + CMake + GoogleTest | 重点实战 `std::span`、`std::bit_cast`、`constexpr`/`consteval`、`std::ranges`、`std::jthread` |
| 协议解码层 | `std::span<const std::byte>` + `std::bit_cast` + `constexpr` 字节序转换 | 避免传统 `reinterpret_cast` 触发严格别名（Strict Aliasing）未定义行为 |
| 并发分发模型 | SPMC（1 写多读）无锁广播环形队列（Broadcast RingBuffer） | 单个解码线程写入，多个下游策略/聚合/存储消费者独立按各自游标读取，互不阻塞 |
| 容灾与追平层 | 旁路异步恢复协调器（`RecoveryManager`）+ `KV-store` 只读回溯 | 零侵入 `MatchCore` 热路径；基于“先缓存新增量 + 异步拉取 `mc/snap` & `mc/wal` + 序列号重叠合并”消除追赶死循环 |
| 行情聚合层 | 时间对齐滑动窗口 + `std::ranges` 声明式聚合管道 | 清晰表达过滤、分组、OHLCV 计算与异常值剔除逻辑 |
| 存储与回测层 | `KV-store` 批量写入 + 时间编码前缀 `Scan` + DuckDB 数据源适配器 | 充分利用 LSM-Tree 有序键空间特性，支持毫秒级时间区间 K 线、L2 切片与逐笔读取 |
| MatchCore 接入层 | `MarketFeedSink` 适配器 + 有界入口队列 | 解耦 Egress 调用栈与 FeedHub 消费线程，队列满时阻塞反压且不丢帧 |

---

## 2. 整体分层架构与数据流

### 2.1 系统分层架构

`FeedHub` 既可接收 `MatchCore` 吐出的 `MarketDataDelta`，也可接收外部模拟/真实二进制 UDP/TCP 行情源，同时兼顾**外部策略/风控直连消费**与**统一存储归档**：

```text
+-------------------------------------------------------------------+
| 上游行情源 (MatchCore::Egress MarketFeedFrame / 二进制 UDP/TCP 行情流) |
+-------------------------------------------------------------------+
                 | MarketFeedFrame 或 Raw Byte Stream
                 | MatchCore 路径先经 MarketFeedSinkAdapter 复制入队
                 v
+-------------------------------------------------------------------+
| [Layer 1] 零拷贝帧解码与定序校验层 (Decoder & GapDetector)          |
|  - std::bit_cast 解析定长帧头 -> 校验 Magic -> 检查 seq_num 连续性   |
+-------------------------------------------------------------------+
                 | Decoded Tick / OrderDelta
                 v
+-------------------------------------------------------------------+
| [Layer 2] 1写多读无锁广播总线 (BroadcastRingBuffer<Event>)         |
+-------------------------------------------------------------------+
        |                        |                        |
        v                        v                        v
+-------------------+   +----------------------+   +------------------+
| [Consumer A]      |   | [Consumer B]         |   | [Consumer C]     |
| L2 盘口镜像重建    |   | 多周期 OHLCV 聚合器   |   | 异步 KV 归档线程  |
+-------------------+   +----------------------+   +------------------+
   |             |         |                |         ^      ^      ^
   | (实时直连)   | (定时)  | (实时订阅)      | (闭合)  |      |      |
   v             |         v                |         |      |      |
[高频策略/风控]   |      [中低频策略引擎]     |         |      |      |
(Top-N/BBO/OBI)  |      (OnBarClosed回调)   |         |      |      |
                 |                          |         |      |      |
                 +---(500ms/1s L2切片)------+---------+      |      |
                                            +--(闭合K线)-----+      |
                                            (逐笔Tick直接读取)------+
                                                              |
                                                              v
                                                   [底层 KV-store / Raft]
                                                   (md/l2, md/bar, md/tick)

        \                        |                        /
         \---- [kGapDetected / kOverrun 异步补偿通道] ----/
                                 |
                                 v
                +---------------------------------+
                | [Side-Channel] RecoveryManager  |
                | 只读查询 KV-store 中的 MatchCore |
                | mc/snap/{sym}/meta + 活跃订单  |
                | & mc/wal/{sym}/{seq}            |
                +---------------------------------+
```

### 2.2 1 写多读无锁广播模型（SPMC Broadcast）

下游策略引擎、K 线聚合器和 KV 归档线程的消费速度各不相同，传统多队列拷贝浪费内存，单队列加锁又会拖慢行情解码。本模块采用**单生产者多消费者广播环形队列**：
- 生产者独占写入槽位，写入完成后通过 `std::atomic<uint64_t>::store(..., std::memory_order_release)` 推进全局 `write_seq_`。
- 每个消费者维护独立的本地游标 `read_seq_`（`alignas(64)` 隔离），通过 `acquire` 读取 `write_seq_` 后采用乐观二次校验零拷贝读取槽位，慢消费者落后的检测由水位差触发 `kOverrun` 并交由旁路恢复流程对齐，绝不阻塞主解码线程。

### 2.3 零侵入 `MatchCore` 的多消费者异常恢复机制

为在不修改 `MatchCore` 架构且不干扰其热路径的前提下解决网络丢包（`kGapDetected`）与内部慢消费覆写（`kOverrun`），`FeedHub` 直接复用 `MatchCore` 已持久化在 `KV-store` 中的权威冷路径数据。最新快照由 `mc/snap/{symbol_id}/meta` 指向当前世代，活跃挂单保存在 `mc/snap/{symbol_id}/{snap_id:012d}/ord/{seq_num:020d}`，后续增量为 `mc/wal/{symbol_id}/{seq_num:020d}` 定序指令流；`FeedHub` 按各消费者状态特性实施差异化追平：

1. **Consumer A（`L2OrderBook`）—— 暂存增量 + 快照重叠合并（防追赶死循环）**：
   - **状态切换与增量暂存**：收到 `kOverrun` 或 `kGapDetected` 时，将盘口标记为 `kRecovering`（暂停对外输出错误 BBO 及落盘失真切片），**前台消费线程不停顿**，继续全速从广播队列读取新到达的增量消息并缓存至本地 `pending_deltas_` 队列（从 `resume_seq` 起记），避免二次覆写。
   - **后台拉取与重放对齐**：`RecoveryManager` 异步读取 `mc/snap/{symbol_id}/meta` 和其当前世代活跃挂单（附带快照截止序列号 `snap_seq`）。若 `snap_seq < resume_seq`，则补充扫描 `mc/wal` 追至 `resume_seq`；随后用快照重建基准盘口，丢弃 `pending_deltas_` 中 `seq_num <= snap_seq` 的已包含增量，按序重放 `seq_num > snap_seq` 的所有暂存增量，完成后切回 `kNormal`。
2. **Consumer B（`BarAggregator`）—— 脏桶标记与 WAL 成交区间回溯**：
   - 收到 `kOverrun` / `kGapDetected` 时，立即给当前未闭合的时间桶打上 `is_incomplete = true` 标记（防止策略误用残缺 K 线）。
   - 向 `RecoveryManager` 提交缺失序列号区间 `[lost_seq_start, lost_seq_end]`，后台扫描 `mc/wal/{symbol_id}/` 取得订单命令；由于 WAL 不直接保存成交，调用侧使用 MatchCore 订单簿重放得到遗漏成交，再补算回对应时间桶的 `High / Low / Volume / Turnover`。恢复期间新成交暂存，全部补算成功后再事务性合并。
3. **Consumer C（`KvMarketStore`）—— 优先写新 + 异步空洞补录**：
   - 归档线程发生 `kOverrun` 时，不阻塞最新行情（含 L2 切片、闭合 K 线与最新 Tick）落盘，仅将断档区间 `[last_persisted_seq + 1, new_read_seq - 1]` 登记至可合并、可分批裁剪的待补录账本，优先批量写入最新数据；低峰期由后台任务重放 `mc/wal` 并转换出对应归档记录，补齐空洞后更新 `md/ckpt/{feed_id}`。

### 2.4 MatchCore Egress 行情适配器

`feedhub::MatchCoreFeedSinkAdapter` 实现 `matchcore::MarketFeedSink`，由联动层注入 `EgressRouter`：

1. `PublishMarketFeed(const trading::MarketFeedFrame&)` 在 Egress 单线程中同步调用，适配器必须在返回前复制 48 字节帧到 FeedHub 的有界入口队列。
2. 入口队列满时阻塞形成反压，不丢弃帧；FeedHub 消费线程再按 FIFO 转换 `L2LevelUpdate`、`Trade`、`SnapshotBegin` 和 `SnapshotEnd`。
3. 转换后的事件必须携带原 `feed_seq_num`，统一交给 `GapDetector`；`kMarketFeedFlagDelete` 与 `kMarketFeedFlagSnapshot` 不得被适配器吞掉。

---

## 3. 核心 C++20 机制与协议设计

### 3.1 `std::bit_cast` 与 `constexpr` 零拷贝解码

C++20 引入的 `std::bit_cast` 允许在编译期和运行期安全地将字节序列按值解释为 POD 结构体，彻底替代不安全的 `reinterpret_cast`：

```cpp
namespace feedhub {

#pragma pack(push, 1)
struct RawTickWire {
  uint16_t magic;        // 0x4648 ("FH")
  uint8_t msg_type;      // 1: Add, 2: Modify, 3: Cancel, 4: Trade
  uint8_t reserved;
  uint32_t symbol_id;
  uint64_t seq_num;
  uint64_t timestamp_ns;
  int64_t price;         // 定点数
  int64_t qty;
};
#pragma pack(pop)

static_assert(sizeof(RawTickWire) == 40);
static_assert(std::is_trivially_copyable_v<RawTickWire>);

constexpr uint32_t ByteSwap32(uint32_t v) {
  return ((v & 0xFF000000u) >> 24) | ((v & 0x00FF0000u) >> 8) |
         ((v & 0x0000FF00u) << 8) | ((v & 0x000000FFu) << 24);
}

inline std::optional<RawTickWire> DecodeTick(std::span<const std::byte> frame) {
  if (frame.size() < sizeof(RawTickWire)) return std::nullopt;
  std::array<std::byte, sizeof(RawTickWire)> buf{};
  std::copy_n(frame.begin(), sizeof(RawTickWire), buf.begin());
  auto wire = std::bit_cast<RawTickWire>(buf);
  // 按需执行大端转主机字节序并校验 magic
  if (wire.magic != 0x4648) return std::nullopt;
  return wire;
}

} // namespace feedhub
```

### 3.2 Consumer A / Consumer B 的双路分发接口设计

为同时满足外部实时策略直连（低延迟内存访问）与内部历史归档（`KvMarketStore` 批量入库），两大聚合消费者均提供标准解耦输出契约：
* **Consumer A（`L2OrderBook`）**：
  1. **实时直连视图**：提供无锁/双缓冲只读快照查询 `GetTopN()` 及微结构指标 `MidPrice()` / `Spread()` / `Imbalance()`，供外部高频策略与风控网关微秒级直接读取；
  2. **定时切片回调**：支持配置采样间隔（如 `500ms` / `1s`），时间桶跨越时触发 `OnL2Snapshot(const L2Snapshot&)` 回调送入 `KvMarketStore` 批量持久化（避免高频盘口抖动打爆存储 I/O）。
* **Consumer B（`BarAggregator`）**：
  1. **多播回调订阅**：支持注册多个 `OnBarClosed(const OhlcvBar&)` 观察者回调，一路直推外部中低频 CTA/趋势策略引擎触发信号，另一路接入 `KvMarketStore` 持久化入库。

微架构实现约束：
- L2 写线程串行更新完整档位，通过固定双缓冲发布 `L2Snapshot`；只有变动价格
  进入 Top-10 边界时才重建档位数组，BBO/Top-N 查询不获取互斥锁。
- `BarAggregator` 的周期状态和单笔闭合结果使用与四个周期对应的定长数组；
  `OnTrade` 由单一消费线程驱动且不获取互斥锁。观察者列表以双缓冲发布不可变
  快照，注册和注销不阻塞行情更新。
- `DecodeBatch` 接受模板回调并直接内联调用方 lambda，不经过 `std::function`。

### 3.3 基于 `std::ranges` 的 K 线聚合管道

对时间窗口内收集到的成交切片（`std::span<const TradeTick>`），利用 C++20 `std::ranges` 进行声明式过滤与聚合，代码简洁且无额外容器拷贝：
- 使用 `std::views::filter` 剔除无效价格/测试单；
- 计算窗口内 `Open`（首笔）、`High`（`ranges::max`）、`Low`（`ranges::min`）、`Close`（末笔）、`Volume` 与 `Turnover`（用于计算精确 VWAP）。

---

## 4. KV-store 行情键空间与 DuckDB A 股日线验证设计

### 4.1 KV-store 有序键设计

为了充分利用 `KV-store`（LSM-Tree）的有序 `Scan` 能力，Key 按时间大端/零填充字典序编码（同时只读复用 `MatchCore` 的 `mc/snap/*` 与 `mc/wal/*` 键空间进行异常恢复）：

| 数据类型 | Key 编码格式 | Value 内容 | 查询场景 |
| :--- | :--- | :--- | :--- |
| L2 盘口切片快照 | `md/l2/{symbol_id}/{ts_ms:013d}` | 定长 `L2Snapshot`（`last_seq_num` + Top-10 买卖档位价格/总量/笔数） | 按时间范围 `Scan` 回测盘口微观结构因子（如 OBI、点差） |
| K 线数据（OHLCV） | `md/bar/{symbol_id}/{period}/{ts_sec:012d}` | `open, high, low, close, volume, turnover, is_incomplete` | 按时间范围 `Scan` 拉取指定标的 K 线序列 |
| 逐笔成交归档 | `md/tick/{symbol_id}/{ts_ns:019d}_{seq}` | `price, qty, side` | 高频逐笔回放与微结构分析 |
| 序列号断点 | `md/ckpt/{feed_id}` | `last_seq_num, last_ts_ns` | 重启后校验是否漏收行情及驱动异步补录 |
| MatchCore 快照元信息 | `mc/snap/{symbol_id}/meta` | `latest_snap_id, last_seq_num, last_feed_seq_num, best_bid, best_ask` | 定位恢复使用的当前世代 |
| MatchCore 活跃挂单 | `mc/snap/{symbol_id}/{snap_id:012d}/ord/{seq_num:020d}` | 定序号、订单号、账户、价格、剩余数量和方向 | 重建基准盘口 |
| MatchCore 定序 WAL | `mc/wal/{symbol_id}/{seq_num:020d}` | 完整 `trading::OrderCommand` | 按序列号区间补读指令 |

### 4.2 DuckDB A 股日线数据联动方案

与 `MatchCore` 的 `IDailyBarSource` 保持统一的数据源抽象，直接对接本地量化项目的 **DuckDB A 股日线数据库**（同时保留内存 Mock 实现以支持无外部库依赖的独立单元测试）：
1. **基准历史库导入**：通过 `DailyBarImporter` 调用 `IDailyBarSource`（`DuckDbBarSourceAdapter`）从本地 DuckDB 读取指定标的与日期区间的 A 股日线（`Open/High/Low/Close/Volume`），统一转换为 `int64_t` 定点数并写入 `md/bar/{symbol}/1d/{ts_sec:012d}`，验证 `KV-store` 批量写入与百万行 `Scan` 延迟。
2. **聚合一致性对拍**：用 DuckDB 读出的 A 股某日 `Open/High/Low/Close/Volume` 驱动合成逐笔二进制行情帧喂给 `FeedHub` 完整流水线，检查 `BarAggregator` 最终聚合成的 `1d` K 线与 DuckDB 原始 A 股日线是否完全吻合。

---

## 5. 工程目录结构与测试验证方案

### 5.1 工程目录结构

```text
feedhub/
├── CMakeLists.txt           # 依赖 trading_common 与 MatchCore 接口
├── include/feedhub/
│   ├── protocol/    # wire_format.h, decoder.h, gap_detector.h
│   ├── bus/         # broadcast_ring_buffer.h
│   ├── book/        # l2_order_book.h
│   ├── aggregator/  # bar_aggregator.h, vwap_calculator.h
│   ├── recovery/    # recovery_manager.h
│   ├── storage/     # kv_market_store.h, daily_bar_importer.h
│   └── integration/ # matchcore_feed_sink.h
├── src/
└── tests/
    ├── unit/        # std::bit_cast 解码、Gap 检测、K 线边界对齐、快照重叠合并测试
    ├── integration/ # DuckDB A 股日线导入 KV-store、Scan 区间回测与模拟 Overrun 补偿测试
    └── bench/       # 1 写多读广播吞吐量与解码纳秒延迟测试
```

### 5.2 分阶段开发路线图

| 阶段 | 里程碑名称 | 核心交付物 | 阶段验收标准 |
| :--- | :--- | :--- | :--- |
| M1 | MatchCore 接入、零拷贝解码与广播总线 | `MatchCoreFeedSinkAdapter`、`RawTickWire` 解码器、`GapDetector`、SPMC `BroadcastRingBuffer` | Egress 帧零丢失且序号/标志保持，粘包/半包/乱序/丢包单测通过，TSan 零竞态 |
| M2 | L2 盘口重建与 K 线聚合 | `L2OrderBook`（含实时 BBO 视图与定时切片回调）、`BarAggregator`（支持 `1s/1m/1d` 与多播回调） | 跨分钟/跨日边界 K 线切换、L2 切片采样与合成流对拍 100% 精确 |
| M3 | `KV-store` 归档与 DuckDB 回测 | `KvMarketStore`（支持 `md/l2`、`md/bar`、`md/tick` 写入与 `Scan`）、`DailyBarImporter`（对接 DuckDB） | 全量 A 股日线从 DuckDB 导入 `KV-store` 并通过时间区间 `Scan` 校验 |
| M4 | 旁路异常恢复与状态对齐 | `RecoveryManager`（基于 `mc/snap` & `mc/wal` 的三消费者差异化追平） | 模拟丢包与慢消费 Overrun 后，L2 盘口、K 线与归档数据 100% 无损追平 |
