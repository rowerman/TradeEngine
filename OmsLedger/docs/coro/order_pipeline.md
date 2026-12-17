# 订单协程流水线

## 负责功能

`OrderCoroPipeline` 提供新单和撤单协程入口，并返回明确的流水线状态。

新单执行顺序：

1. 校验请求字段和唯一 `req_id`；
2. 通过 `IdempotencyGuard` 获取或分配全局 `order_id`；
3. 通过 `OrderFeeTermsProvider` 固化 maker/taker 费率；
4. 使用 `RiskAwaiter` 等待 RiskGate 决策；
5. 风控通过后提交 Working 状态、原始冻结价和冻结资金。Strong-Sync 模式
   等待 `CommitWorking()` 落盘；Fast-Journal 模式写入 SHM 日志后由
   `AsyncPersistenceWorker` 异步批量落盘；
6. Working 提交或日志发布成功后投递 MatchCore。

撤单不执行新单幂等映射，使用默认零费率，不写 Working 或冻结资金；风控通过
后直接投递目标 `order_id` 的撤单命令。

## 调用关系

- 被哪些模块调用：外部接单入口或后续运行时线程。
- 调用了哪些模块：`IdempotencyGuard`、`RiskAwaiter`、费率提供端口、
  Working 事务端口和 MatchCore 命令入口。

## 修改注意事项

- 新单必须在风控通过且 Working 提交或定序日志发布成功后才能投递 MatchCore。
- 风控拒绝、结果字段不匹配、落盘失败时不得投递 MatchCore。
- `OrderWorkingStore` 的单次调用必须同时完成订单 Working 状态和资金冻结；
  具体 RaftProxy 事务适配器还需按 `order_id` 实现事务幂等。
- 服务端分配的 `order_id` 只能写入命令副本，不能信任客户端预填值。
- 撤单以 `req_id` 区分并发请求，不能复用新单的 `client_order_id` 映射。
