# Sequencer

## 职责

- 从 MPSC 入口汇聚多个上游线程提交的 `OrderCommand`、时段切换和集合竞价
  控制命令。
- 由唯一 Sequencer 线程分配从配置起点开始的全局连续 `seq_num`。
- 按 `symbol_id % N` 将 `SequencedCommand` 路由到独立的 SPSC shard 队列。
- 时段切换使用同一个全局序号广播到全部 shard；集合竞价按标的所属 shard
  路由。
- 目标 shard 队列满时施加反压，不丢弃已定序命令。

## 依赖关系

- 依赖 `MpscQueue` 接收上游并发命令。
- 依赖 `SpscRingBuffer` 向各 `MatchingShard` 单向传递命令。
- 依赖 `trading_common` 的 `SpinWait` 处理入口空闲与 shard 队列反压。
- 被 `MatchingShard` 通过其 shard 队列引用消费。

## 使用约束

- `Submit` 可由多个生产者并发调用；`DispatchBatch` 和 `Run` 只能由一个线程调用。
- `DispatchBatch` 遇到满 shard 队列时会等待，调用前必须启动对应 shard 消费者。
- 停止 `Run` 前应先停止上游提交，并等待所有已提交命令进入 shard 队列。
- `ShardQueue` 的访问用于启动阶段接线，不应在 Sequencer 运行期间并发调用。
- 构造时可选择分级退避或绑核纯忙等策略；绑核模式仅用于与竞争线程隔离的
  独占 CPU，默认使用分级退避。

## 修改注意事项

- 序号只能在命令成功进入目标 shard 队列后更新为已派发。
- 路由变更必须保持全局定序；不得让多个线程同时分配 `seq_num`。
- `SequencedCommand` 不得加入堆分配成员，以免破坏队列无锁传输。
- 控制命令仍使用固定大小传输体，`SequencerInputQueue` 必须同时保持
  `Push(OrderCommand)` 和新增控制入口的背压语义。
- 队列成功推进后必须复位退避状态，避免后续短等待直接进入线程让出阶段。
