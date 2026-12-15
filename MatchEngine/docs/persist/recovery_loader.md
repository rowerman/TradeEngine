# RecoveryLoader 与异步快照写入

## 职责

- `AsyncSnapshotWriter` 通过单消费者 MPSC 队列接收多个撮合 shard 的 WAL 和快照，
  在独立冷路径线程中按投递顺序调用 `SnapshotBackend`。
- `RecoveryLoader` 从最新世代快照重建单标的订单簿，再重放快照位点后的 WAL。
- 恢复完成后生成完整初始 L2 行情帧，供 FeedHub 重建一致盘口。

## 依赖关系

- 依赖 `OrderBook` 处理快照订单和 WAL 中的新单、撤单命令。
- 依赖 `SnapshotBackend` 完成 WAL、世代快照和旧世代清理。
- `MatchingShard` 通过 `SnapshotPersistenceSink` 投递工作，不直接执行 KV I/O。
- 被启动恢复流程和撮合分片持久化流程调用。

## 异步写入

1. shard 拉取已定序命令后，先将完整 `OrderCommand` 投递为 WAL 工作，再执行撮合。
2. 每累计 N 条命令，shard 在当前命令位点为所有标的建立活跃槽位位图。
3. 后续命令间隙按每步最多 256 条订单分批导出，每个最多 256 条的容器块随请求移交。
4. 每个标的的 `snap_id` 在快照完成时加一，并与全局定序号、行情序号水位一起投递。
5. `PublishSnapshotOwned` 把订单容器所有权交给写入器；旧实现默认通过
   `PublishSnapshot(const SnapshotRequest&)` 兼容。
6. 单个 `AsyncSnapshotWriter` 消费队列，先写 WAL；遇到快照工作时在后台线程拼接
   分块并写全部订单，再切换 `meta`，最后清理前一世代。

队列满时生产者让出 CPU 并重试，不能丢弃工作。后端写入失败后写入器进入失败状态，
后续投递返回 `false`，由撮合线程停止继续处理。

## 恢复顺序

1. `LoadLatest` 读取最新 `meta`、当前世代活跃订单和 `last_seq_num` 之后的 WAL。
2. 快照订单按 `seq_num` 升序重新提交为限价单，恢复价位和同价 FIFO。
3. WAL 按 `seq_num` 升序重放；其他标的造成的定序号空洞是合法情况。
4. 校验最终盘口不交叉，并更新恢复结果的最佳买卖价和最后定序号。
5. 按买盘价格从优到劣、卖盘价格从优到劣生成全量 L2 档位。
6. 输出 `SnapshotBegin`、若干 `L2LevelUpdate`、`SnapshotEnd`，全部带快照标志，
   `feed_seq_num` 从 `last_feed_seq_num + 1` 开始连续递增。

任一 KV 操作、载荷解析、订单重放或序号校验失败时，`Load` 返回 `false`，不修改调用方
已有结果。

## 测试

- 内存 KV 用例覆盖快照后撤单、WAL 重放、初始 L2 帧和两个世代清理。
- `SurvivesKillNineAfterTwoSnapshots` 使用文件持久化 KV 在子进程处理 5 万条命令，
  完成两次快照后由父进程发送 `SIGKILL`，再重新加载并校验 5 万条活跃订单。

## 修改注意事项

- 每个标的的命令必须继续由唯一 shard 线程处理，保证 WAL 和快照投递顺序。
- WAL 投递必须先于订单簿状态修改。
- 快照请求的分块容器移交给写入器后，shard 不得再引用其中订单数据。
- 快照必须保持统一触发位点；修改或删除原订单时先保留旧值，新订单不得进入已建立
  位图的快照。
- 快照文件不要求按定序号输出；恢复器会在重放前按 `seq_num` 排序。
- 恢复期间会丢弃重放产生的 ACK、撤单和 L2 增量，最终只发布完整 L2 快照。
- 不得在全部快照订单写完前更新 `meta`，也不得清理仍为当前世代的订单前缀。
