# CancelRatioRule 异常撤单比

## 负责功能

账户滑动窗口样本数达到配置下限后，在计入本次待处理撤单的前提下校验撤单
占比；未超过阈值放行，超过阈值返回 `kRateLimited`。

## 调用关系

- 被哪些模块调用：`RiskShard` 的静态 `RiskPipeline`。
- 调用了哪些模块：账户 `RateLimitState` 中基于
  `SlidingWindowCounter` 的申报与撤单计数。
- 只有订单通过完整风控并由 OMS 确认后，账户才调用
  `RecordOrder()` / `RecordCancel()`，规则本身只读计数。

## 修改注意事项

- 新单不进入撤单比分支，直接返回通过。
- 样本数为
  `max(order_count, prospective_cancel_count)`，其中
  `prospective_cancel_count` 已包含当前撤单。
- 样本数小于 `min_cancel_ratio_samples` 时不做比例拦截。
- BPS 乘法使用 `__int128`，恰好等于阈值允许，超过阈值才拒绝。
- 通过时保持 `RiskDecision` 不变；拒绝统一通过 `RejectInPlace()` 写入。
