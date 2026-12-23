# 客户端幂等键

## 负责功能

`IdempotencyGuard` 将账户号和客户端订单号规范化为
`oms/idem/{account_id}/{client_order_id}`，并保证同一幂等键只对应一个全局
`order_id`。

- 首次提交通过 `raftpd::IdAllocator` 分配新号，并原子写入幂等映射。
- 重复提交直接返回已持久化的订单号，不再消耗新号。
- 并发提交由存储端 `PutIfAbsent()` 收敛，调用方采用实际写入 KV 的胜出值。
- 映射值使用十进制无符号整数。

## 调用关系

- 被哪些模块调用：后续 `OrderCoroPipeline` 在新单接入阶段调用。
- 调用了哪些模块：依赖 `IdempotencyStore` 持久化端口和
  `raftpd::IdAllocator` 的全局号段分配。

## 修改注意事项

- `IdempotencyStore::PutIfAbsent()` 必须在同一个 RaftProxy 事务内完成读取与
  写入，不能由调用方拆成普通 Get/Put。
- 并发写入失败的一方会丢弃已分配号，订单号允许空洞，但不得回退或重复。
- 已存在值必须是严格十进制、非零且可完整解析的 `OrderId`，否则返回
  `kCorruptRecord`。
- 幂等键在订单创建后不可变，客户端订单号不能复用为另一笔订单。
