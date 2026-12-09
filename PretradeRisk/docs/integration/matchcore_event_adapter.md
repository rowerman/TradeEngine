# MatchCoreEventAdapter Egress 回报适配器

## 负责功能

实现 `matchcore::MatchEventSink`，接收 Egress 分发的
`trading::MatchEvent`，按 maker/taker 或事件账户拆分为账户分片任务。

## 调用关系

- 被哪些模块调用：MatchCore `EgressRouter` 通过 `MatchEventSink` 同步调用。
- 调用了哪些模块：`MatchEventRouter` 接口；生产实现为 `RiskGateway`。

## 路由规则

- `TradeEvent` 先向 maker 投递，再向 taker 投递。
- maker 方向是 aggressor 的对侧，taker 方向是 aggressor。
- 即使 maker 和 taker 账户相同，也必须投递两次，分别结算买方和卖方订单。
- `OrderAckEvent`、`OrderCanceledEvent`、`OrderRejectedEvent` 按
  `account_id` 投递一次。
- 每次 `PublishMatchEvent()` 都先复制事件，再完成全部目标队列投递后返回。

## 修改注意事项

- 分片入口队列均有界；队列满时阻塞反压，不能丢弃资金或持仓回报。
- 所有适配器对象必须存活到 Egress 线程停止并汇合。
- 适配器会话计数使用原子变量，记录发布事件数、成功投递数和失败数。
- 当前 `OrderRejectedEvent` 只完成分片路由，不额外定义资金回滚语义。
