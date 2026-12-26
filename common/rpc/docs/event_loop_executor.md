# EventLoopExecutor 与 AsyncSleep

## 职责

- `EventLoopExecutor` 将 `te::net::EventLoop` 适配为
  `te::coro::Executor`，供协程跨线程切换到指定 IO 线程。
- `LoopAlive` 保存循环存活状态和受互斥锁保护的裸指针。调用方与异步回调
  通过 `std::weak_ptr<LoopAlive>` 访问循环，不长期保存 `EventLoop*`。
- `TryPost` 允许调用方处理停机时丢弃的任务；被接受但未执行的任务在销毁时
  恰好调用一次 `on_drop`。
- `ShutdownAndQuit` 先阻止新任务，再让已排队任务排在停机哨兵之前执行。
- `AsyncSleep` 在指定执行器上等待定时器，支持通过 `std::stop_token` 取消，
  并把正常和取消恢复都送回原 IO 线程。

## 依赖关系

- 被 RPC 运行时、调用表、客户端重试逻辑及协程测试使用。
- 调用 `te::net::EventLoop` 的任务、定时器和退出接口。
- 使用 `te::coro::Executor` 接口和 `OperationCancelled` 异常。

## 修改注意事项

- 锁顺序固定为 `LoopAlive::mu -> EventLoop::mutex_`；不得在持锁时调用用户
  回调。
- `Post`、`TryPost`、定时器创建与取消都必须在 `LoopAlive::mu` 内判活并
  调用对应的 `EventLoop` 接口，避免判活后循环被销毁。
- `SleepState::mu` 只用于短暂访问共享状态；调用 `CancelTimer` 或
  `TryPost` 前必须释放它。
- `std::stop_callback` 位于 awaiter 上，`await_resume` 必须先在无锁状态下
  重置它，避免与并发取消形成锁顺序反转。
- 普通定时器回调直接在循环线程恢复协程；外部取消必须先取消定时器，再经
  `TryPost` 恢复协程。
