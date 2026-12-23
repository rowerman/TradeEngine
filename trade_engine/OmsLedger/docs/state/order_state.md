# 订单状态

## 负责功能

`include/omsledger/state/order_state.h` 用 `std::variant` 表示订单生命周期：

- `StateCreated`：新单已创建，保存委托数量和限价。
- `StateWorking`：订单在撮合中，保存剩余量、累计成交量、原始冻结价、
  冻结资金和不可变费率条款。
- `StateFilled`：订单全部成交，保存成交总量、均价和总费用。
- `StateCanceled`：订单已撤销，保存累计成交量和撤销数量。
- `StateRejected`：订单被拒绝，保存统一拒绝原因。

`IsTerminal()` 将 `Filled`、`Canceled`、`Rejected` 判定为终态。

## 调用关系

- 被哪些模块调用：`OrderStateMachine` 维护状态跃迁；订单流水线和清结算
  模块后续也会使用该状态模型。
- 调用了哪些模块：仅使用 `trading_common` 的 `Qty`、`Price`、
  `OrderFeeTerms` 和 `RejectReason`。

## 修改注意事项

- `orig_freeze_price` 必须保留接单时冻结价格，不能用后续成交价覆盖。
- `fee_terms` 在订单创建后保持不可变，成交手续费按实际 maker/taker 角色
  从该快照计算。
- 所有 `std::visit` 必须通过 `overloaded` 显式列出五个分支，新增状态时由
  编译器强制发现遗漏。
- 状态本身不执行跃迁；合法跃迁和乱序回报处理属于 `OrderStateMachine`。
