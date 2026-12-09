# OmsLedger 模块文档

OmsLedger 是订单主状态、账户资金与持仓、成交清算明细的唯一权威账本。
Phase 0 已建立可链接 `trading_common` 与 `RaftProxy` 客户端的工程骨架。

## 模块索引

- [构建系统](build_system.md)

## 依赖关系

- 依赖同级 `trading_common` 的公共交易类型。
- 通过 `raftproxy_txn` 接入 RaftProxy MVCC 客户端能力。
- 状态机、幂等器、清结算和权威账本存储尚未实现。

## 修改约束

- 修改依赖目标名时必须同步检查 `omsledger::omsledger` 的传递依赖。
- RaftProxy 和 RaftKV 路径变化时应通过 CMake 缓存变量覆盖。
