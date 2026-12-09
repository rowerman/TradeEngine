# 订单状态机

## 负责功能

`OrderStateMachine` 为单个订单消费 `trading::MatchEvent`，执行以下跃迁：

- `Created + OrderAck -> Working`；
- `Working + TradeEvent -> Working / Filled`；
- `Working + OrderCanceledEvent -> Canceled`；
- `Created + 新单 OrderRejectedEvent -> Rejected`；
- 撤单拒绝保持 `Working`。

状态机按订单身份校验账户、标的和方向，并校验成交后剩余量是否连续。
重复 `trade_id` 和重复 Ack 返回 `kDuplicate`；终态后的迟到事件返回
`kIgnored`；字段不匹配或数量不连续返回 `kInvalidEvent`。

## 调用关系

- 被哪些模块调用：后续 `ReportDispatcher` 按 `order_id` 选择实例并驱动。
- 调用了哪些模块：`order_state.h` 的强类型状态和
  `trading_common/events.h` 的回报契约。

## 修改注意事项

- 一个实例只处理一个订单，调用方必须串行化同一订单的事件。
- 所有失败先校验后修改，不能留下部分成交累计。
- `trade_id` 去重是进程内状态机幂等保护，持久化成交幂等仍由
  `oms/trd/{date}/{trade_id}` 事务负责。
- 终态保护阻止状态回退；迟到事件需要由调用方根据返回结果写入审计日志。
- `StateFilled.total_fee` 由清结算阶段补齐，本状态机不计算手续费。
