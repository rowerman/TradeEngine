# 二进制行情解码与 K 线聚合器（FeedHub）逐特性开发与验收清单（Feature Record）

本清单将 `FeedHub` 拆分为 **5 个阶段、12 个可独立编码与验证的 Feature**，聚焦 C++20 零拷贝视图、并发广播、`KV-store` 时序查询以及零侵入 `MatchCore` 的旁路容灾追平。

## Phase 0：工程脚手架

### \[x\] F0.1 初始化 C++20 工程结构

* **目标**：搭建 `feedhub` 工程骨架，启用 C++20、ASan/TSan 编译预设与 GoogleTest，保留可选接入本地 DuckDB 库与 `KV-store`/`RaftProxy` 客户端的 CMake 开关。

* **文件位置**：`CMakeLists.txt`、`include/feedhub/`、`src/`、`tests/`

* **测试验收**：`smoke_test` 编译运行通过。

### \[x\] F0.2 MatchCore Egress 行情适配器

* **目标**：实现 `feedhub::MatchCoreFeedSinkAdapter`，作为 `matchcore::MarketFeedSink` 接入 `MatchCore::EgressRouter`。收到 `trading::MarketFeedFrame` 后立即复制到 FeedHub 有界入口队列，保持 FIFO 和原始 `feed_seq_num`，不得依赖 Egress 调用栈上的临时引用。

* **文件位置**：`include/feedhub/integration/matchcore_feed_sink.h`、`src/integration/matchcore_feed_sink.cc`、`tests/integration/matchcore_feed_sink_test.cc`、`CMakeLists.txt`

* **核心约束**：入口队列满时阻塞反压；将 `L2LevelUpdate`、`Trade` 及后续快照帧转换为内部事件后统一交给 `GapDetector` 和广播总线；删除标志与快照标志必须原样保留。

* **测试验收**：连续注入 100,000 个 L2/成交帧，验证 `feed_seq_num`、方向、价格、数量、删除标志和快照编号无损且顺序一致；并发生产/消费测试在 TSan 下零告警。

## Phase 1：零拷贝协议解码与 1 写多读广播总线

### \[x\] F1.1 定长二进制协议定义与 `std::bit_cast` 解码器

* **目标**：使用 `std::span<const std::byte>`、`std::bit_cast` 与 `constexpr` 字节序转换实现无未定义行为的零拷贝解包。

* **文件位置**：`include/feedhub/protocol/wire_format.h`、`include/feedhub/protocol/decoder.h`

* **必写函数**：`DecodeBatch(std::span<const std::byte> buf, std::function<void(const RawTickWire&)> on_msg)`（返回已消费字节数，自动处理半包残留）。

* **测试验收**：构造连续拼接的多条二进制帧并按随机字节切分喂入，验证解包结果与原结构体 100% 一致，ASan/UBSan 零告警。

### \[x\] F1.2 行情序列号校验与缺口检测器（`GapDetector`）

* **目标**：识别行情流中的丢包、乱序与重复帧，维护预期序列号 `expected_seq_`。

* **文件位置**：`include/feedhub/protocol/gap_detector.h`

* **必写函数**：`GapStatus OnSequence(uint64_t seq_num)`（返回 `kInOrder` / `kDuplicate` / `kGapDetected`）。

* **测试验收**：模拟连续流中插入重复包与跳号丢包，验证状态判定精确。

### \[x\] F1.3 1 写多读无锁广播环形队列（`BroadcastRingBuffer`）

* **目标**：支持单个解码线程写入，多个下游模块（L2 盘口、K 线聚合、KV 存储）各自按独立游标无锁读取。

* **文件位置**：`include/feedhub/bus/broadcast_ring_buffer.h`

* **核心数据结构**：

  * `std::array<T, Capacity> ring_`

  * `alignas(64) std::atomic<uint64_t> write_seq_{0};`

  * `ConsumerCursor`：持有 `alignas(64) uint64_t read_seq_{0};` 并提供 `TryRead(T& out)`（乐观二次校验并检测是否被慢消费覆盖返回 `kOverrun`）。

* **测试验收**：1 个写线程 + 3 个不同消费速度的读线程并发跑 500 万条消息，TSan 零竞态警告。

## Phase 2：L2 盘口镜像重建与多周期 K 线聚合

### \[x\] F2.1 精简 L2 盘口镜像（`L2OrderBook`）

* **目标**：消费 `MarketDataDelta` 重建本地 Top-10 买卖盘口，计算中间价（MidPrice）与点差（Spread）；对外暴露实时只读查询视图（供高频策略/风控直连）及固定时间切片回调 `OnL2Snapshot`（供存储层周期归档），并预留快照重置接口。

* **文件位置**：`include/feedhub/book/l2_order_book.h`、`src/book/l2_order_book.cc`

* **必写函数**：`ApplyDelta(...)`、`GetTopN()`、`SetSnapshotCallback(...)`、`ResetFromSnapshot(...)`（供 Phase 4 恢复闭环调用）。

* **测试验收**：与 `MatchCore` 输出的增量行情联动，校验重建后的 Top-5 盘口与 `MatchCore` 内部快照 100% 吻合，验证定时切片回调按预期频率触发。

### \[x\] F2.2 基于 `std::ranges` 的多周期 OHLCV 聚合器（`BarAggregator`）

* **目标**：按 `std::chrono` 周期（1s / 1m / 1d）对齐时间戳，实时聚合开盘价、最高价、最低价、收盘价、成交量与 VWAP，支持多播 `OnBarClosed` 回调（同时分发给实时策略订阅端与存储归档端）及不完整桶标记（`is_incomplete`）。

* **文件位置**：`include/feedhub/aggregator/bar_aggregator.h`、`src/aggregator/bar_aggregator.cc`

* **核心逻辑**：时间桶跨越时触发多播 `OnBarClosed(const OhlcvBar&)` 回调并开启新桶，支持使用 `std::views::filter` 过滤异常成交标记。

* **测试验收**：喂入跨越多分钟边界的模拟成交序列，验证每根闭合 K 线的 OHLCV 与手工计算完全一致，且多路观察者均能收到回调。

## Phase 3：`KV-store` 时序归档与 DuckDB A 股日线回测验证

### \[x\] F3.1 `KvMarketStore` 批量写入与时间区间 `Scan`

* **目标**：将定时 L2 盘口切片（`md/l2/{symbol}/{ts_ms:013d}`）、闭合 K 线（`md/bar/{symbol}/{period}/{ts:012d}`）与逐笔成交（`md/tick/...`）批量写入 `KV-store`，维护 `md/ckpt/{feed_id}` 序列号断点。

* **文件位置**：`include/feedhub/storage/kv_market_store.h`、`src/storage/kv_market_store.cc`

* **必写函数**：`WriteL2SnapshotsBatch(...)`、`QueryL2Snapshots(...)`、`WriteBarsBatch(...)`、`QueryBars(symbol, period, start_ts, end_ts, limit)`（调用 `KV-store` / `RaftProxy` 范围 `Scan`）。

* **测试验收**：写入 10,000 根连续分钟 K 线与 L2 盘口切片，执行任意起止时间区间查询，校验返回数量与有序性 100% 正确。

### \[x\] F3.2 DuckDB A 股日线导入器与聚合一致性对拍

* **目标**：通过与 `MatchCore` 统一的 `IDailyBarSource`（`DuckDbBarSourceAdapter`）读取本地 DuckDB A 股日线数据库导入至 `KV-store`（保留内存 Mock 回退以支持无外部库单测），并用日线驱动生成的模拟逐笔成交验证 `BarAggregator` 闭合日线的一致性。

* **文件位置**：`trading_common/include/trading_common/daily_bar_source.h`、`include/feedhub/storage/daily_bar_importer.h`、`include/feedhub/storage/duckdb_daily_bar_source.h`、`src/storage/daily_bar_importer.cc`、`src/storage/duckdb_daily_bar_source.cc`、`tests/storage/daily_bar_importer_test.cc`、`tests/integration/ashare_verify_test.cc`

* **必写接口与函数**：`trading::IDailyBarSource`、`feedhub::DuckDbDailyBarSource`、`DailyBarImporter::ImportToStore(...)`。

* **核心约束**：公共契约不依赖 DuckDB；查询日期为闭区间；价格和 VWAP 使用四位定点；导入器把交易日转换为 UTC 日桶，整批校验后写入，失败不得产生部分写入。

* **测试验收**：成功从 DuckDB 读取真实 A 股日线导入 `KV-store` 并通过 `QueryBars` 完整读出；验证模拟逐笔聚合出的日线 `High/Low/Close/Volume` 与 DuckDB 原始日线 100% 吻合。

### \[x\] F3.3 RaftKV 行情存储客户端适配器

* **目标**：实现 `feedhub::RaftKvMarketKvClient`，把 `KvMarketStore` 使用的同步 `MarketKvClient` 端口适配到真实 `raftkv::KVClient`。适配器负责阻塞等待异步 Get/Write/Scan 回调，并将真实 KV 范围扫描的多个分页合并为完整有序结果。

* **文件位置**：`include/feedhub/storage/raftkv_market_kv_client.h`、`src/storage/raftkv_market_kv_client.cc`、`tests/integration/raftkv_market_store_integration_test.cc`

* **核心约束**：`Apply` 按输入顺序逐项调用 RaftKV Put/Delete，任一操作失败返回 `false`；`Scan` 必须通过后继 Key 继续分页，不能只返回第一页；默认构建不要求 RaftKV，启用 `FEEDHUB_WITH_KV_STORE` 后才构建真实适配目标。

* **测试验收**：启动真实单节点 `raftkv::KVServer` 和 `raftkv::KVClient`，经 TCP 写入 L2、K 线、Tick 与断点并通过 `KvMarketStore` 查询；停止服务后使用相同数据目录重启，再次查询验证数据持久化。

## Phase 4：旁路异常恢复与多消费者状态追平

### \[x\] F4.1 旁路恢复协调器（`RecoveryManager`）与 `KV-store` 快照/WAL 读取

* **目标**：在不修改 `MatchCore` 的前提下，封装只读查询 `KV-store` 中 `mc/snap/{symbol_id}/meta`、当前世代活跃挂单键与 `mc/wal/{symbol_id}/{seq:020d}` 定序日志的异步补偿客户端。

* **文件位置**：`include/feedhub/recovery/recovery_manager.h`、`src/recovery/recovery_manager.cc`

* **必写函数**：`RequestBookRecovery(symbol_id, resume_seq)`、`RequestWalRange(symbol_id, start_seq, end_seq)`；均返回 `std::future` 对应的恢复结果。

* **测试验收**：对接模拟/真实 `KV-store` 中的 `MatchCore` 快照与 WAL 数据，验证能精确解析出最新世代活跃挂单、`resume_seq` 之前的盘口 WAL 和指定闭区间内的历史指令；覆盖稀疏全局序列号、快照缺失、无效请求和损坏载荷。

### \[x\] F4.2 三大消费者差异化状态追平闭环

* **目标**：打通 `kGapDetected` 与 `kOverrun` 后的状态自动修复，消除慢恢复追赶死循环。

* **文件位置**：`include/feedhub/book/l2_order_book.cc`、`include/feedhub/aggregator/bar_aggregator.cc`、`include/feedhub/storage/kv_market_store.cc`

* **核心逻辑**：

  * `L2OrderBook`：收到 `kOverrun` 或 `kGapDetected` 时切换 `kRecovering`，恢复期间查询返回空盘口并暂存后续增量；待快照、WAL 重放事件和暂存增量在临时盘口中校验通过后，剔除 `<= snap_seq` 的旧增量并原子提交。

  * `BarAggregator`：将当前未闭合桶标记为 `is_incomplete = true`，恢复期间暂存新成交；通过 `RequestWalRange` 取得订单命令后使用 MatchCore 订单簿重放出漏收成交，并与暂存成交按时间顺序事务性合并。

  * `KvMarketStore`：登记可合并、可分批裁剪的断档区间，最新消息仍优先落盘；低峰期将 `mc/wal` 重放结果写入归档、裁剪断档并更新 `md/ckpt/{feed_id}`。

* **测试验收**：已使用真实广播队列慢消费覆写与 `GapDetector` 跳号，并通过 MatchCore 快照/WAL 重放验证 `L2OrderBook` 盘口深度、`BarAggregator` 闭合 K 线与 `KvMarketStore` 归档记录和断档账本追平无丢包基准。
