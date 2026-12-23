# OmsLedger 模块文档

OmsLedger 是订单主状态、账户资金与持仓、成交清算明细的唯一权威账本。
Phase 0 已建立可链接 `trading_common` 与 `RaftProxy` 客户端的工程骨架。
强类型订单状态是后续状态机、协程编排和清结算的业务语义基础。

## 模块索引

- [订单状态](state/order_state.md)
- [订单状态机](state/state_machine.md)
- [客户端幂等键](state/idempotency.md)
- [风控协程唤醒桥](coro/risk_awaiter.md)
- [F2.3 RiskAwaiter 优化基准](bench/20261215-f23-risk-awaiter.md)
- [订单协程流水线](coro/order_pipeline.md)
- [回报分发器](coro/report_dispatcher.md)
- [F2.4 回报分发器优化基准](bench/20261215-f24-report-dispatcher.md)
- [MatchCore Egress 回报适配器](integration/matchcore_event_adapter.md)
- [启动状态导出](clearing/state_exporter.md)
- [日终对账器](clearing/eod_reconciler.md)
- [RaftProxy 事务账本存储](storage/raftproxy_txn_store.md)
- [Working 订单异步落盘](storage/async_persistence_worker.md)
- [构建系统](build_system.md)

## 依赖关系

- 依赖同级 `trading_common` 的公共交易类型。
- 复用同级 `MatchEngine` 的 `MatchEventSink` 接口。
- 使用同级 `PretradeRisk` 的 `AccountInitialState` 作为启动恢复契约。
- 通过 `raftproxy_txn` 接入 RaftProxy MVCC 客户端能力。
- 通过 `raftpd_metadata` 接入全局订单号段分配。
- 通过 `event_bus` 的 `ShmSubscriber` 消费 F4.3 Working 定序日志。
- 风控唤醒桥已改为固定槽位表、内联投递回调和单线程完成队列；回报分发器
  采用预分配无锁 MPSC 队列；订单协程流水线、MatchCore 回报适配器、
  权威启动状态导出和日终对账已实现。

## 修改约束

- 修改依赖目标名时必须同步检查 `omsledger::omsledger` 的传递依赖。
- RaftProxy 和 RaftKV 路径变化时应通过 CMake 缓存变量覆盖。
- 新增订单状态时必须同步更新所有显式 `std::visit` 穷举访问点。
- 已进入终态的订单只允许审计记录，不允许再次推进业务状态。
