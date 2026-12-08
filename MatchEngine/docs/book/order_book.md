# OrderBook

## 职责

- 管理单个交易标的的限价买卖盘口和活动订单索引。
- 按价格优先、时间优先撮合 Limit、Market、IOC 和 FOK 新单。
- 支持按订单号撤单，并维护价位总量、订单数及最佳买卖价。
- 通过 `MatchOutputSink` 发布订单事件和 `L2LevelDelta` 档位增量。
- 支持按最佳价格优先导出 Top-N 或全量买卖盘快照。
- 支持按全局定序号遍历活跃订单，供世代快照导出和恢复对拍。

## 依赖关系

- 依赖 `OrderNode`、`PriceLevel` 和 `OrderPool` 管理订单与价位内 FIFO。
- 订单节点分配策略可注入，默认使用 `OrderPool`，性能基准可替换为标准堆分配。
- 使用 `std::pmr` 有序价位表和活动订单索引。
- 依赖 `trading_common/events.h` 的订单命令与公共事件契约。
- 由 `MatchingShard` 独占调用，并使用其传入的全局定序号记录挂单。

## 撮合规则

- 买单从最低卖价开始，卖单从最高买价开始，成交价使用被动方价格。
- Limit 未成交余量进入盘口；Market 和 IOC 未成交余量立即撤销。
- FOK 在修改盘口前检查可成交数量，不足时直接拒绝。
- Cancel 必须匹配活动订单和账户，成功后从价位和索引中同时移除。
- 挂单、成交和撤单每次改变档位总量或订单数时发布一条 L2 增量。
- 档位清空时 L2 增量为 `new_total_qty = 0`、`new_order_count = 0`。

## 修改注意事项

- `OrderBook` 不是线程安全的，每个实例只能由一个撮合线程访问。
- 活动订单只允许一个 `order_id`，节点由注入的分配策略释放。
- 自定义节点分配策略必须提供默认构造、`Acquire()` 和 `Release(OrderNode*)`。
- 自定义策略的分配失败应返回空指针，`Release` 不得抛出异常。
- 已定序命令应调用带 `seq_num` 的 `Process` 重载，避免订单节点使用局部序号。
- 快照导出必须使用 `ForEachActiveOrderBySequence`，不能依赖哈希索引顺序。
- 输出接收器必须同时实现 `OnMatchEvent` 和 `OnL2Delta`。
- 后续修改 L2 增量逻辑时必须保持当前成交和订单状态更新顺序。
- 修改成交事件字段时需同步 `trading_common` 契约和下游 OMS/RiskGate。
