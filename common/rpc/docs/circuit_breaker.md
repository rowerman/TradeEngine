# CircuitBreaker

`CircuitBreaker` 根据调用结果控制节点访问，避免远端连续故障期间继续发送请求。
它只依赖 RPC 状态定义，不依赖网络、协程或业务模块。

## 使用方式

并发场景推荐先用 `TryAcquire()` 获取 `std::optional<Permit>`（携带单调递增的
`epoch` 与 `is_probe` 标志）。返回 `std::nullopt` 时直接产生
`RpcStatus::kCircuitOpen`，不得再调用远端节点。请求得到终态后用
`RecordResult(permit, status)`、`RecordSuccess(permit)` 或
`RecordFailure(permit)` 回报；过期 `epoch` 或非探测 `HalfOpen` 回报会被自动忽略，
防止旧周期的迟到回包破坏单探测不变量。

`AllowRequest()` 是 `TryAcquire().has_value()` 的便捷封装，配合无 `Permit` 的
`Record*` 重载仅适用于请求不会跨 `open_duration` 迟到的场景。

## 状态转换

- `Closed` 允许请求。连续远端失败达到 `failure_threshold` 后进入 `Open`；成功
  会清零连续失败计数。
- `Open` 拒绝请求。冷却时间 `open_duration` 结束后，下一次
  `TryAcquire()` / `AllowRequest()` 进入 `HalfOpen` 并放行唯一探测。
- `HalfOpen` 已有探测在途时拒绝其他请求。探测成功回到 `Closed`，远端失败回到
  `Open` 并从此时重新计算冷却时间。
- 客户端语义错误（`kBadRequest`、`kMethodNotFound`、`kCancelled`）和
  `kLoopStopped` 不是远端故障，不改变 `Closed` 计数；`HalfOpen` 中收到这些
  状态时仅当匹配当前探测才释放探测名额，状态保持 `HalfOpen`。
- `RpcStatus::kCircuitOpen` 在两个 `RecordResult` 重载中均被显式忽略，不会误计为
  远端故障或释放探测槽。

每次状态转换与 `Reset()` 都会递增 `epoch_`。`CurrentState()` 用于观测，`Reset()`
清除状态、探测槽和全部计数。

## 并发约束

所有状态和计数都由一个 `std::mutex` 保护。`HalfOpen` 的检查与在位标记在同一
临界区完成，因此每个半开阶段最多只有一个并发探测。自定义时钟在内置互斥锁下
串行调用，时钟对象本身如需在测试线程中调整，必须由调用方自行保证无数据竞争。
