# Working 订单异步落盘

## 负责功能

`AsyncPersistenceWorker` 消费 Fast-Journal 中的
`WorkingOrderCommit`，按批调用 `OrderWorkingStore::CommitWorkingBatch()`，
把新单 Working 状态及资金、持仓冻结提交到 RaftProxy MVCC 事务。

`LedgerWorkingOrderStore` 为同步与异步模式提供统一的事务实现：

- 一批订单共用一个 `LedgerTransaction`，全部写入成功后一次提交；
- 同一订单已存在时校验记录一致性并跳过，支持 SHM 日志重放；
- 买卖订单分别更新账户余额或账户持仓，任意一条失败都不提交整批。

## 处理流程

```text
OrderCoroPipeline
  -> RuntimeWorkingStore
  -> ShmPublisher<WorkingOrderCommit>
  -> AsyncPersistenceWorker
  -> OrderWorkingStore::CommitWorkingBatch()
  -> LedgerWorkingOrderStore
  -> RaftProxy MVCC 事务
```

worker 从日志读取一批记录后调用一次批量存储接口。只有事务成功才把已持久化
序号推进到本批最后一条；失败时保留内存批次重试。日志覆盖或重试耗尽会把
worker 标记为失败，`WaitForDrain()` 不会返回成功。

## 调用关系

- 被哪些模块调用：`TradeBridge::TradingRuntime` 创建、启动、排空并读取统计。
- 调用了哪些模块：`event_bus::ShmSubscriber`、
  `OrderWorkingStore::CommitWorkingBatch()`；
  `LedgerWorkingOrderStore` 使用 `LedgerTransactionFactory` 的 MVCC 事务。

## 修改注意事项

- `WorkingOrderCommit` 必须保持可平凡复制，修改公共交易结构后要重新校验 SHM
  槽位大小兼容性。
- 持久化序号只能在整批事务成功后推进，失败重试不能跳过日志记录。
- worker 是单消费者；需要多消费者时不能共用同一个 `ShmSubscriber` 游标。
- 重启后从当前日志保留窗口恢复；下游存储必须保持按 `order_id` 幂等。
- 新增下游存储实现时，应覆盖 `CommitWorkingBatch()` 才能获得单事务批提交
  语义；默认实现只是逐条调用 `CommitWorking()`。
