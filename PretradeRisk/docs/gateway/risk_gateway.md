# RiskGateway 多分片网关

## 负责功能

按 `account_id % M` 将 `RiskOrderRequest` 路由到固定数量的 `RiskShard`，
管理分片线程生命周期，并向 OmsLedger 提供决策读取和 MatchCore 命令投递
接口，同时提供 OmsLedger 权威状态的启动灌入接口。

## 调用关系

- 被哪些模块调用：OmsLedger 提交风控请求、读取 `RiskDecision`，并在冻结
  事务落盘成功后调用 `PublishToMatchCore()`；`MatchCoreEventAdapter` 通过
  `MatchEventRouter` 投递 Egress 回报。
- 调用了哪些模块：M 个 `RiskShard`、`ConfigKvStore` 和 MatchCore 的
  `MpscQueue<OrderCommand, N>` 入口。
- 继承关系：实现 `MatchEventRouter`，供 `MatchCoreEventAdapter` 投递回报。

## 接口边界

- `LoadInitialState()` 仅允许在 `Start()` 前调用，整批校验成功后按
  `account_id % M` 写入各分片；非法快照或重复账户不会留下部分恢复状态。
- `Submit()` 多生产者并发调用，入口队列满时阻塞反压。
- `PopDecisions()` 只能由一个 OmsLedger 回调消费者调用。
- `PublishToMatchCore()` 只接收不含费率的原始 `OrderCommand`；费率由
  OmsLedger 固化，不能进入 MatchCore。
- `Start()` 前完成账户和持仓初始化；停止前先停止所有请求生产者。
- 新进程恢复时优先使用 `LoadInitialState()` 一次性恢复可用/冻结资金、
  持仓和活跃订单；简单的空账户测试可继续使用 `RegisterAccount()`。
- `Stop()` 会等待各分片排空已入队请求和对应决策。

## 修改注意事项

- 同一账户必须始终映射到同一分片，避免余额、持仓和 STP 并发修改。
- 入口、决策和下游队列都必须有界，不能以静默丢弃换取非阻塞。
- `RiskShard` 的 MPSC 入口只允许一个消费者，不能为每个请求另起线程。
- Egress 回报必须按 maker/taker 角色分别投递；同一账户的双边成交不能
  合并为一次投递。
