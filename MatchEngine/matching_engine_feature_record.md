# 核心撮合引擎（MatchCore）逐特性开发与验收清单（v2 对齐版）

本清单将 `MatchCore` 拆分为 **5 个阶段、13 个可独立编码与验证的 Feature**，严格对齐 `trading_common` 公共契约与全系统联调规范。

---

## Phase 0：工程脚手架与公共契约接入

### [x] F0.1 初始化 C++20 工程结构并接入 `trading_common`

- **目标**：搭建 `matchcore` CMake 工程，链接公共契约库 `trading_common`，配置 ASan / UBSan / TSan 预设。
- **文件位置**：`CMakeLists.txt`、`include/matchcore/`、`src/`、`tests/`
- **测试验收**：`smoke_test` 成功引入 `trading_common/events.h` 并编译通过。

---

## Phase 1：并发队列与 PMR 内存基座

### [x] F1.1 防伪共享 SPSC 无锁环形队列（`SpscRingBuffer`）

- **目标**：实现单生产者单消费者无锁队列，供 `Sequencer -> MatchingShard` 与 `MatchingShard -> Egress/Persist` 内部高速通道使用。
- **文件位置**：`include/matchcore/common/spsc_queue.h`
- **核心数据结构**：`alignas(64) std::atomic<size_t> head_`、`tail_` + 本地索引缓存，C++20 `requires` 约束容量为 2 的幂。
- **测试验收**：2 线程压测 1,000 万条消息零丢失，TSan 零告警。

### [x] F1.2 多生产者单消费者入口队列（`MpscQueue`）

- **目标**：承接上游 `OmsLedger` 多协程工作线程向唯一 `Sequencer` 线程并发投递已落盘冻结的 `OrderCommand`。
- **文件位置**：`include/matchcore/common/mpsc_queue.h`
- **必写函数**：`Push(const T&)`、`PopBatch(std::vector<T>& out, size_t max_batch)`。
- **测试验收**：4 个生产者线程各写 250 万条指令，1 个消费者线程批量读取，总数与校验和一致，TSan 零告警。

### [x] F1.3 `std::pmr` 预分配对象池（`OrderPool`）

- **目标**：消除撮合热路径动态堆分配，保证百万次下单撤单零 `malloc`/`free` 抖动。
- **文件位置**：`include/matchcore/book/pmr_pool.h`
- **测试验收**：重载全局 `operator new` 计数，验证热路径循环 50 万次分配与回收期间堆分配次数为 0。

---

## Phase 2：限价订单簿与核心撮合逻辑

### [x] F2.1 侵入式价位链表 `PriceLevel` 与 `OrderNode`

- **目标**：实现同价位内 FIFO 双向链表，支持 $O(1)$ 尾部挂单、头部吃单与任意节点撤单。
- **文件位置**：`include/matchcore/book/order_node.h`、`include/matchcore/book/price_level.h`
- **测试验收**：单测覆盖头/中/尾节点摘除与 `total_qty`/`order_count` 精确更新。

### [x] F2.2 `OrderBook` 撮合核心与双边 `TradeEvent` 产出

- **目标**：基于 `trading::OrderCommand` 实现 Limit / Market / IOC / FOK / Cancel 全套撮合规则，成交时产出完整双边 `trading::TradeEvent`（含买卖双方 `order_id`/`account_id`/`leaves_qty`）。
- **文件位置**：`include/matchcore/book/order_book.h`、`src/book/order_book.cc`
- **测试验收**：覆盖跨多档吃单、FOK 失败零改动、IOC 余量撤单、重复 `order_id` 拒绝等 15+ 用例。

### [x] F2.3 L2 档位增量（`L2LevelDelta`）与盘口快照导出

- **目标**：在每次挂单、撤单、成交改变价位总量时精确产出 `L2LevelDelta`（档位清空时 `new_total_qty = 0`），并支持导出全量 Top-N / 全档位初始快照供 `FeedHub` 启动对齐。
- **文件位置**：`src/book/order_book.cc`
- **测试验收**：随机执行 10 万笔指令，用吐出的 `L2LevelDelta` 从零重建简易盘口，与 `OrderBook` 内部快照 100% 一致。

---

## Phase 3：多分片引擎与 `Egress` 连续编号汇总

### [x] F3.1 `Sequencer` 与 N 个 `MatchingShard` 流水线

- **目标**：实现 `MpscQueue -> Sequencer(赋 seq_num) -> N 条 SPSC -> MatchingShard(按 symbol_id % N)`。
- **文件位置**：`include/matchcore/engine/sequencer.h`、`include/matchcore/engine/matching_shard.h`
- **测试验收**：4 个分片线程并发撮合 100 万笔多标的订单，TSan 零告警。

### [x] F3.2 `EgressRouter` 单线程汇总与 `feed_seq_num` 全局连续重编

- **目标**：轮询 N 个分片的输出 SPSC 队列，从持久化断点续接并统一分配严格单调递增（步长 +1）的 `feed_seq_num`（同时 `trade_id` 使用 `RaftPD::IdAllocator` 预分配号段，重启不归零），封装为 48 字节 `trading::MarketFeedFrame` 推送给 `FeedHub`，同时分发 `trading::MatchEvent` 给 `RiskGate` 与 `OmsLedger`。
- **文件位置**：`include/matchcore/engine/egress_router.h`、`src/engine/egress_router.cc`
- **测试验收**：多标的并发跨档成交下，校验输出流的 `feed_seq_num` 严格从 1 开始连续递增，零跳号、零乱序。

### [x] F3.3 纯撮合百万级吞吐与延迟基准测试

- **目标**：使用 `std::chrono::steady_clock` 统计 100 万笔指令的吞吐与 P50/P99/P99.9 延迟。
- **文件位置**：`tests/bench/match_bench.cc`
- **测试验收**：产出 `std::allocator` vs `std::pmr` 对象池的延迟对比数据。

### [x] F3.4 RaftPD 成交号段适配器

- **目标**：实现 `RaftPDTradeIdRangeAdapter`，将 `raftpd::IdAllocator::AllocateRange(count, first_id, last_id)` 适配为 `TradeIdRangeAllocator`，供 Egress 预取连续成交号段；RaftPD 返回不可用或状态错误时向 Egress 传播失败，由 Egress 保留待处理成交。
- **文件位置**：`include/matchcore/integration/raft_trade_id_adapter.h`、`src/integration/raft_trade_id_adapter.cc`、`CMakeLists.txt`
- **核心约束**：通过可配置的 `RAFTPD_SOURCE_DIR` 接入 RaftPD 元数据目标；Egress 核心不直接包含 RaftPD 类型。适配器负责把状态码映射为 `Acquire` 的布尔结果，并保证切换后的号段不回退。
- **测试验收**：使用内存 `ReserveBatch` 构造 `raftpd::IdAllocator`，覆盖首批号段、号段耗尽、跨号段范围和 `StepDown` 失败；验证 Egress 输出成交 ID 严格唯一且递增。

---

## Phase 4：带 `snap_id` 的异步 KV 快照与崩溃恢复

### [x] F4.1 `SnapshotBackend` 适配器（世代快照 + 旧世代清理）

- **目标**：对接 `KV-store` / `RaftProxy`，实现 `mc/snap/{symbol_id}/{snap_id:012d}/ord/{seq_num:020d}`、`mc/snap/{symbol_id}/meta` 与 `mc/wal/{symbol_id}/{seq_num:020d}` 的读写与旧快照清理。
- **文件位置**：`include/matchcore/persist/kv_snapshot_store.h`、
  `src/persist/kv_snapshot_store.cc`、
  `include/matchcore/integration/raftkv_snapshot_kv_client.h`、
  `src/integration/raftkv_snapshot_kv_client.cc`
- **测试验收**：连续生成 `snap_id = 1` 与 `snap_id = 2`（期间撤掉旧单），验证旧世代被清理且读回仅含最新活跃挂单。

### [ ] F4.2 异步冷路径线程与 `RecoveryLoader` 重放恢复

- **目标**：在撮合间隙双缓冲导出快照至持久化线程；重启时先加载最新 `snap_id` 盘口，再重放 `last_seq_num` 之后的增量 WAL，并向 `FeedHub` 发送初始 L2 快照帧。
- **文件位置**：`include/matchcore/persist/recovery_loader.h`
- **测试验收**：撮合 5 万笔触发 2 次快照后执行 `kill -9`，重启恢复后校验盘口逐档价格、数量与订单队列顺序 100% 一致，零僵尸订单。
