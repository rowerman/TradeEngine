# OrderBook

## 职责

- 管理单个交易标的的限价买卖盘口和活动订单索引。
- 按价格优先、时间优先撮合 Limit、Market、IOC 和 FOK 新单。
- 支持按订单号撤单，并维护价位总量、订单数及最佳买卖价。
- 通过 `MatchEventSink` 按 Ack、成交、余量撤销、拒单的顺序发布公共事件。

## 依赖关系

- 依赖 `OrderNode`、`PriceLevel` 和 `OrderPool` 管理订单与价位内 FIFO。
- 使用 `std::pmr` 有序价位表和活动订单索引。
- 依赖 `trading_common/events.h` 的订单命令与公共事件契约。
- 后续由 `MatchingShard` 独占调用。

## 撮合规则

- 买单从最低卖价开始，卖单从最高买价开始，成交价使用被动方价格。
- Limit 未成交余量进入盘口；Market 和 IOC 未成交余量立即撤销。
- FOK 在修改盘口前检查可成交数量，不足时直接拒绝。
- Cancel 必须匹配活动订单和账户，成功后从价位和索引中同时移除。

## 修改注意事项

- `OrderBook` 不是线程安全的，每个实例只能由一个撮合线程访问。
- 活动订单只允许一个 `order_id`，节点由 `OrderPool` 释放。
- F2.3 新增 L2 增量时必须保持当前成交和订单状态更新顺序。
- 修改成交事件字段时需同步 `trading_common` 契约和下游 OMS/RiskGate。
