# RateLimitRule 速率限制与撤单比

## 负责功能

使用最近 1000ms 滑动窗口限制账户新单频率和撤单频率，并保留既有组合式
撤单比检查。新单与撤单分别进入独立判断分支；需要单独组合撤单比规则时
使用 `CancelRatioRule`。

## 调用关系

- 被哪些模块调用：`RiskPipeline` 的新单和撤单风控分支。
- 调用了哪些模块：两个 `SlidingWindowCounter`；账户状态由 Context 的
  `rate_limit` 成员提供。
- OMS 确认新单或撤单后，调用 `RecordOrder()` / `RecordCancel()` 记录。

## 修改注意事项

- 风控检查只读取计数，不能在规则拒绝或后续规则拒绝时污染窗口。
- 新单和撤单计数必须独立，不能共用一个窗口。
- 撤单比样本数为 `max(order_count, prospective_cancel_count)`。
- 撤单比必须使用整数 BPS 和 `__int128` 中间乘法，恰好等于阈值放行。
- 热路径使用 `steady_clock::now()`；测试使用 `CheckAt()` 显式推进时间。
- 状态不内置锁，只能由同一 `RiskShard` 内的账户串行路径访问。
