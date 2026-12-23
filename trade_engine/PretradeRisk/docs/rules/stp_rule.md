# SelfTradePreventionRule 自成交防范

## 负责功能

维护单个账户在各标的上的活跃限价单，按最高买价和最低卖价拦截同账户
交叉订单。状态支持成交剩余量更新和撤单移除。

## 调用关系

- 被哪些模块调用：`RiskPipeline` 的新单风控链。
- 调用了哪些模块：`trading_common` 的订单类型；账户状态由 Context 的
  `self_trade_prevention` 成员提供。
- 后续由 AccountContext/Gateway 在订单确认后调用 `AddOrder()`，在成交或
  撤单回报后调用 `UpdateLeaves()` / `RemoveOrder()`。

## 修改注意事项

- 只有价格为正的限价单能进入活跃订单状态，市价/IOC/FOK 不得挂入价位表。
- 订单必须在通过全部风控并由 OMS 确认后才能加入 STP 状态。
- 限价买价达到最低卖价、卖价达到最高买价时必须拒绝。
- 市价单只要存在任意对手活跃订单就必须拒绝。
- 同一价位支持多笔订单，最后一笔移除后才能删除价位。
- 状态不内置锁，只能由同一 `RiskShard` 内的账户串行路径访问。
