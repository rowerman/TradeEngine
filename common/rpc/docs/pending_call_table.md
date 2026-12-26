# PendingCallTable

`PendingCallTable` 管理一个发起方 `EventLoop` 上的在途 RPC 请求，并为响应、
超时、取消、断线和服务端循环停止提供统一的恰好一次完成语义。

## 职责

- `Register` 为请求建立单一 `CallState` 控制块，并在超时为正时登记定时器。
- `CompleteResponse`、`CompleteError` 和 `Cancel` 原子认领完成权，先移除表项和
  清理定时器，再恢复协程。
- `FailAll` 批量认领所有在途请求；表析构时以 `kLoopStopped` 关闭并失败剩余请求。
- `AwaitCall` 提供取消感知 awaiter。`std::stop_callback` 只由 awaiter 持有，
  `await_resume()` 在不持任何锁时将其移除。

## 依赖

本模块调用 `te::rpc::EventLoopExecutor` 的存活令牌和投递接口，使用
`te::coro::Callback` 恢复等待协程。它不依赖业务模块。

## 并发约束

- 跨线程即时完成先把回调复制进投递任务；`TryPost` 失败或任务被丢弃时，原回调
  以 `kLoopStopped` 完成，不能留下永久挂起。
- 表锁和 `CallState::timer_mu` 只保护数据结构。不得在持锁时调用回调、`TryPost`、
  `EventLoop::RunAfter` 或 `CancelTimer`。
- 超时回调只持有 `CallState` 和表状态的弱引用。`TimerGuard` 在定时器被循环析构
  丢弃时直接完成等待者，不再向正在销毁的循环投递任务。
- 修改锁相关逻辑时，需要重新运行四个预设和多轮 TSan 竞态测试。
