# 回报分发器

## 负责功能

`ReportDispatcher` 消费 `trading::MatchEvent`，并维护已接单订单的
`OrderStateMachine`：

- 提供构造期预分配的有界 MPSC 无锁环形队列，唯一消费线程按 FIFO 读取；
- 队列满时生产端通过无锁退避等待空位，不使用互斥锁或条件变量，也不跳过、
  覆盖事件；
- `TryPop()` 非阻塞读取，接口满足 `trading::OrderInputChannel`；`WaitPop()`
  在无数据时自旋退避并在收到停止令牌后返回空值；
- 订单 Ack、撤单完成和新单拒绝按单边 `order_id` 路由；
- 双边 `TradeEvent` 同时路由给 maker 与 taker；
- 双边状态均成功推进后，调用一次清结算事务端口；
- 事务成功后提交内存状态，失败时保留原状态。

`TradeSettlementRequest` 同时携带原始 `TradeEvent`、双方接单时固化的
`OrderFeeTerms` 和买方 `orig_freeze_price`。MatchCore 回报不提供手续费，
清结算阶段只使用 OmsLedger 订单记录中的费率。

## 调用关系

- 被哪些模块调用：后续 MatchCore Egress 适配器或回报消费线程调用
  `Enqueue()`；唯一消费线程调用 `TryPop()` 或 `WaitPop()` 后再调用
  `Dispatch()`。
- 调用了哪些模块：`OrderStateMachine` 执行状态跃迁，并通过
  `ReportTransactionSink` 接入 RaftProxy 持久化与清结算。

## 修改注意事项

- 同一订单的事件必须串行进入分发器。
- 队列支持多个生产线程，但只允许一个消费线程调用 `TryPop()`、`WaitPop()`；
  并发调用 `Enqueue()` 的顺序由队列抢占位置确定。
- 队列满时生产端必须等待，不能跳过、合并或覆盖事件；`size()` 在并发场景下
  可能把已预约但尚未发布的槽位计入，只适用于观测和容量校验。
- 双边成交必须同时在两个副本上应用成功后才能触发清算。
- 清算或单边状态提交失败时不能替换原状态机。
- 重复成交和终态迟到事件不得重复触发清算。
- 进程内 `trade_id` 去重不能替代 `oms/trd/{date}/{trade_id}` 持久化幂等。
