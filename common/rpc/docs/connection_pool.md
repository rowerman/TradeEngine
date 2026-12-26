# ConnectionPool

`ConnectionPool` 为一组后端端点保存独立的 `RpcClient`，按健康状态轮询选择节点，
并把连续调用失败或主动探活失败转为摘除状态。达到恢复阈值后，节点重新进入轮询。
`Call()` 会自动记录调用结果；需要自行控制结果分类的调用方可以使用
`RecordCallResult()`、`MarkHealthy()` 或 `MarkUnhealthy()`。
`RecordCallResult()` 忽略客户端语义错误（`kBadRequest`、`kMethodNotFound`、
`kCancelled`）与 `kLoopStopped`，避免误摘除健康节点；主动探活失败仍严格计数。

池与一个 `EventLoop` 强绑定。除终态 `Stop()` 和析构外，所有接口必须在循环线程调用
（以构造时捕获的 `owner_thread_id_` 校验，`Stop()` 后同样可用）。
多个 IO 线程应各自持有独立池，或者把操作提交给池所属的循环。选择路径和健康状态
不依赖跨线程锁；只有终态停止使用同步状态，使并发 `Stop()` 都等待同一轮客户端关闭
完成。所属循环必须在池析构和全部调用任务结束后才可销毁。

配置探活方法后，池使用 `EventLoop::RunEvery` 周期调度轻量 RPC；定时器回调持有
弱引用，在途探活通过 `std::stop_source`、`active_probes_` 与 `ProbeGuard` 跟踪，
避免反向延长池生命期或逃逸至 `~EventLoop()`。每个节点同一时刻最多有一个探活请求，
非正探活超时直接记为失败，不进入客户端调用路径。`Stop()` 发起取消、取消定时器、
清理 `health_probe_in_progress` 并幂等停止全部 `RpcClient`；在非 owner 线程调用时
先有限等待在途探活退出，再调用 `executor_.Invalidate()`。

依赖 `te::net::EventLoop`、`EventLoopExecutor`、`InetAddress` 与
`te::rpc::RpcClient`。重试策略和熔断策略属于后续独立组件，不应写入本模块。
修改时需保持单循环线程访问约束，并确保异步探活不会持有强引用形成生命周期环。
