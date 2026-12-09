# 风控协程唤醒桥

## 负责功能

`RiskAwaiter` 与 `PendingRiskTable` 连接订单协程和 RiskGate 结果队列：

- 以唯一 `req_id` 登记挂起协程的 `std::coroutine_handle<>`；
- 登记后通过投递回调把 `RiskOrderRequest` 送入 RiskGate；
- CallbackLoop 调用 `Complete()` 时按 `req_id` 恢复对应协程；
- 结果早于挂起发布时缓存到待处理项，避免丢失唤醒；
- 协程在结果到达前销毁时撤销登记，避免保留悬空句柄。

投递失败返回 `kSystemUnavailable` 拒绝结果，非法 `req_id` 返回
`kInvalidOrder`。重复登记同一 `req_id` 视为调用方错误并抛出
`std::logic_error`。

## 调用关系

- 被哪些模块调用：后续 `OrderCoroPipeline` 在提交风控请求时使用。
- 调用了哪些模块：使用 `trading_common` 的 `RiskOrderRequest`、
  `RiskDecision` 和 `RejectReason`。

## 修改注意事项

- `RiskAwaiter` 必须先登记再投递请求，不能在 `co_await` 前提前投递。
- `Complete()` 会直接在调用线程恢复协程，调用方应保证该线程是
  CallbackLoop 线程。
- `PendingRiskTable` 必须晚于所有使用它的协程销毁。
- 登记、完成和撤销都经过同一把锁，不能绕过接口直接保存句柄。
