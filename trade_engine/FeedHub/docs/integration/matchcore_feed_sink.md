# MatchCore 行情入口适配器

## 职责

`MatchCoreFeedSinkAdapter` 实现 `matchcore::MarketFeedSink`，由
`EgressRouter` 在单线程中同步调用。适配器把 48 字节
`trading::MarketFeedFrame` 复制到预分配的有界环形队列，供 FeedHub 消费线程
继续执行序列号检查、广播和后续解码。

队列保持 FIFO，完整保留 `feed_seq_num`、时间戳、价格、数量、
`snapshot_id`、标的、帧类型、方向和全部标志位。

## 调用关系

- 被 MatchCore `EgressRouter` 通过 `MarketFeedSink` 接口调用。
- 被 FeedHub 消费线程通过 `TryPop` 或 `WaitPop` 读取。
- 依赖 `matchcore::MarketFeedSink` 和 `trading::MarketFeedFrame`。
- 不调用 GapDetector、广播总线或存储模块。

## 并发与生命周期

- `PublishMarketFeed` 在队列满时阻塞，形成 Egress 反压，不丢弃正常行情。
- `TryPop` 非阻塞；`WaitPop` 在空队列时阻塞。
- `Close` 唤醒所有生产和消费线程；已入队帧仍可排空。
- 应先停止 Sequencer、MatchingShard 和 Egress，再关闭适配器。
- `Close` 后继续调用 `PublishMarketFeed` 会被忽略，因此关闭前必须确认上游
  已停止。

## 修改注意

- 新增 `MarketFeedFrame` 字段时保持整帧复制，不要在适配器内选择性重建字段。
- 队列容量必须大于 0，默认 `8192`；修改默认值需重新评估 TSan 并发测试。
- 转换内部行情事件时应放在 Phase 1 消费侧，不能在 Egress 热路径增加解析工作。
- `kMarketFeedFlagDelete` 和 `kMarketFeedFlagSnapshot` 必须原样传递。

