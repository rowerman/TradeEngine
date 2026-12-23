# MatchCore Egress 回报适配器

## 负责功能

`MatchCoreEventAdapter` 实现 `matchcore::MatchEventSink`，把 Egress
同步分发的 `trading::MatchEvent` 原样写入 `ReportDispatcher` 的有界输入
队列：

- `OrderAckEvent`、`TradeEvent`、`OrderCanceledEvent` 和
  `OrderRejectedEvent` 全部透传；
- 按值复制事件后入队，不保留 Egress 调用栈上的引用；
- 队列满时 `PublishMatchEvent()` 无锁退避等待空位，形成反压；
- 不拆分双边成交、不改字段，也不重新生成 `trade_id`。

## 调用关系

- 被哪些模块调用：MatchCore `EgressRouter` 通过 `MatchEventSink` 同步调用。
- 调用了哪些模块：`ReportDispatcher::Enqueue()`；消费线程随后调用
  `WaitPop()` 或 `TryPop()` 读取事件，再调用 `Dispatch()`。

## 修改注意事项

- 当前适配器运行在 Egress 单线程；`ReportDispatcher` 队列支持多生产者，
  但只允许一个消费线程。
- 队列满时不能返回丢弃事件，否则会破坏订单状态和成交清算的完整性。
- 重复回报必须形成独立队列项，最终业务幂等由状态机和持久化事务处理。
- `trade_id` 必须保留 Egress 已分配的全局值。
