# RiskShard 账户分片

## 负责功能

在单个工作线程内独占一组账户的余额、持仓、限流和 STP 状态，按顺序消费
`RiskOrderRequest`、成交和订单回报任务。

## 调用关系

- 被哪些模块调用：`RiskGateway` 负责创建和启动实例。
- 调用了哪些模块：`RiskPipeline` 组合撤单比、速率限制、涨跌停边界、
  相对价格笼子、自成交防范和资金/持仓预冻结规则；配置读取通过
  `ConfigKvStore` 的双缓冲快照完成。
- 输出到哪里：将带 `req_id` 的决策写入多个分片共享的 MPSC 决策队列。
- 成交任务调用 `AccountContext::ApplyTrade()` 并更新 STP 剩余量；撤单任务
  调用 `ApplyCanceled()` 并同步 STP 状态。

## 修改注意事项

- 每个分片只有一个消费者，账户状态不得由其他线程直接修改。
- 规则链必须完整通过后才记录限流和 STP 状态；拒绝订单不得污染状态。
- 静态规则顺序固定为 `CancelRatioRule -> RateLimitRule ->
  PriceLimitRule -> PriceCageRule -> SelfTradePreventionRule ->
  BalanceRule`，新增规则不得破坏短路语义。
- 未知账户必须 Fail-Closed，返回 `kSystemUnavailable`。
- 账户和持仓初始化只能在分片线程启动前完成；状态检查只能在停止后执行。
- `LoadAccount()` 仅接收 `RiskGateway` 已完成整批校验的账户上下文，不得在
  运行期直接调用。
- 决策队列满时阻塞反压，不能丢弃决策。
- 输入空闲和决策队列反压默认使用分级 `SpinWait`；绑核独占场景可在构造时
  切换为纯忙等，成功推进队列后必须复位退避阶段。
- Egress 事件由 `MatchCoreEventAdapter` 拆分，本模块只消费已经按账户和
  maker/taker 角色路由的任务。
