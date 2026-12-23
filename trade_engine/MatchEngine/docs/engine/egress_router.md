# EgressRouter

## 职责

- 单线程轮询 N 个 `MatchingShard` 输出 SPSC 队列。
- 为 L2 档位更新和成交统一分配从持久化断点续接的连续 `feed_seq_num`。
- 为成交事件分配 RaftPD 号段来源的全局唯一 `trade_id`。
- 将 L2 和成交事件转换为 48 字节 `MarketFeedFrame` 并发布给 FeedHub。
- 将完整 `MatchEvent` 同时分发给 RiskGate 和 OmsLedger。
- 停止时排空已经进入 shard 输出队列的数据。

## 依赖关系

- 依赖 `MatchingShard` 提供的 `ShardOutput` SPSC 输出通道。
- 通过 `TradeIdRangeAllocator` 解耦 `RaftPD::IdAllocator`；
  `RaftPDTradeIdRangeAdapter` 使用 `AllocateRange` 提供实际号段。
- 通过 `MarketFeedSink` 对接 FeedHub。
- 通过两个 `MatchEventSink` 分别对接 RiskGate 和 OmsLedger。

下游适配器分别由各模块提供：

- FeedHub 提供 `MatchCoreFeedSinkAdapter`。
- RiskGate 提供 `MatchCoreEventAdapter`，成交回报拆入 maker/taker 账户分片。
- OmsLedger 提供 `MatchCoreEventAdapter`，完整事件写入 ReportDispatcher 队列。

## 使用约束

- `EgressRouter` 只能由一个线程调用 `PollOne`、`DrainAvailable` 或 `Run`。
- 接入的 shard 输出队列必须是容量为 `kEgressQueueCapacity` 的 `EgressQueue`。
- 首个 `feed_seq_num` 应为持久化行情断点加 1，且不能为 0。
- 成交号段分配器必须返回非零、递增且不小于请求数量的闭区间。
- 成交号段暂时不可用时，Egress 返回 0 并保留当前成交，不向任何下游发布。
- 下游 sink 需要自行保证线程安全或提供有界队列；Egress 不丢弃事件。
- 停止前应先停止上游 Sequencer 和所有 shard，确认输出队列不再新增数据。
- `snapshot_id` 在 F3.2 中固定为 0，初始快照由 Phase 4 接管。

## 修改注意事项

- 非行情 `MatchEvent` 不得消耗 `feed_seq_num`，否则会产生行情跳号。
- `TradeEvent` 必须先改写全局 `trade_id`，再分发 RiskGate 和 OmsLedger。
- 同一 shard 队列中的输出必须按 FIFO 处理，保持命令内事件顺序。
- 新增行情帧字段时必须同步 `trading_common` 的 48 字节布局断言。
