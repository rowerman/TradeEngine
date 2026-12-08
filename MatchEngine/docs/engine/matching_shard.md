# MatchingShard

## 职责

- 独占消费一个 `SequencerChannel`，串行处理分配给本 shard 的已定序命令。
- 按 `symbol_id` 管理相互隔离的 `OrderBook`，每个标的拥有独立盘口和订单池。
- 将 `MatchEvent` 与 `L2LevelDelta` 封装为带原始 `seq_num` 的 `ShardOutput`。
- 保持同一命令产生的事件和 L2 增量的发生顺序。

## 依赖关系

- 依赖 `OrderBook` 执行订单撮合、撤单和 L2 增量生成。
- 输入队列由 `Sequencer` 持有并通过构造函数注入。
- 输出通道由 `EgressRouter` 单线程轮询消费。

## 使用约束

- 每个 `MatchingShard` 只允许一个执行线程访问订单簿。
- 输出通道必须由另一线程及时消费；满队列会阻塞该 shard，形成反压。
- `RegisterSymbols` 应在运行前调用，避免标的首次出现时在热路径创建订单簿。
- `FindBook` 只能在线程停止并汇合后调用。
- `ShardOutput.seq_num` 用于关联来源命令；输出顺序不等于跨 shard 的全局顺序。

## 修改注意事项

- 同一标的的订单必须继续由唯一 shard 串行处理。
- 不得改变同一命令内事件和 L2 增量的发布顺序。
- 增加输出的下游通道时，必须保证所有事件最终被消费，不能在队列满时丢弃。
