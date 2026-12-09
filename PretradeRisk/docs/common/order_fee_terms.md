# OrderFeeTerms 订单费率契约

## 负责功能

描述 OmsLedger 在接单时固化的 maker/taker 费率，并通过
`trading::RiskOrderRequest` 与原始订单命令一起发送给 RiskGate。

## 调用关系

- 被哪些模块调用：OmsLedger 接单和 RiskGate 规则链。
- 调用了哪些模块：`trading_common` 的订单命令和整数交易类型。

## 修改注意事项

- 费率单位为 PPM，maker/taker 均不得超过 1,000,000。
- 买方订单尚未确定 maker/taker 角色时，预冻结使用两档费率的较大值。
- 成交结算按实际 maker/taker 角色选择费率。
- MatchCore 和 Egress 不读取该契约，原始 `TradeEvent` 不携带手续费。
