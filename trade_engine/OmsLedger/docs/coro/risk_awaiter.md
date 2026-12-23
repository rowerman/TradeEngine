# 风控协程唤醒桥

## 负责功能

`RiskAwaiter` 与 `PendingRiskTable` 连接订单协程和 RiskGate 结果队列：

- 以唯一 `req_id` 在固定容量槽位表中登记挂起协程；
- 投递 `RiskOrderRequest`，并等待对应 `RiskDecision`；
- 早到结果直接写回槽位，未挂起协程可立即继续；
- 已挂起协程的完成项进入无锁 SPSC 完成队列，由唯一回调线程恢复；
- 协程提前销毁时撤销槽位，generation 防止陈旧完成项恢复错误协程；
- 槽位表耗尽时 Fail-Closed 返回 `kSystemUnavailable`。

`RiskAwaiter::Submit` 使用固定 32 字节内联存储和函数指针，不持有
`std::function`，普通捕获回调不会产生堆分配。

## 调用关系

- 被哪些模块调用：`OrderCoroPipeline` 在提交风控请求时创建 `RiskAwaiter`；
  `TradingRuntime` 的 Risk 回调线程调用 `Complete()` 与
  `RunCallbacks()`。
- 调用了哪些模块：使用 `trading_common` 的 `RiskOrderRequest`、
  `RiskDecision`、`RejectReason` 和 `SpinWait`。

## 使用约束

- `PendingRiskTable` 容量在构造时确定，表项与完成队列不动态扩容。
- `Complete()` 必须由唯一生产线程串行调用；`RunCallbacks()` 必须由唯一
  消费线程串行调用。两者可在同一线程顺序执行，也可分属两个线程并发。
- 协程注册仍可由多个线程并发执行；槽位表不要求全局锁。
- `RunCallbacks()` 会直接恢复协程，禁止在该线程的回调协程内递归调用。
- `PendingRiskTable` 必须晚于所有使用它的协程销毁。
- 一次请求最多占用一个槽位；`req_id` 在协程完成或撤销前不得复用。

## 修改注意事项

- 必须先登记再投递请求，不能绕过槽位表直接保存协程句柄。
- 槽位写入协程句柄和决策前必须先取得 `Claiming` 状态，发布 `Active` 时使用
  release 语义。
- `Complete()` 不能直接恢复协程；结果必须通过完成队列交给单线程消费者。
- home guard 用于防止并发释放/重注册绕过低位索引的开放寻址查重，不得删除。
- 完成队列为 SPSC；如果未来出现多个完成生产者，必须先替换队列实现。
