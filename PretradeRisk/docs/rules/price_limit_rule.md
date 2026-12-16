# PriceLimitRule 涨跌停价格边界

## 负责功能

根据逐标的涨跌停价和 tick size 校验新单价格；为市价单设置涨停价作为
保守风险价格，防止后续资金冻结使用 `price == 0`。相对昨收价的百分比
偏离由独立的 `PriceCageRule` 校验。

## 调用关系

- 被哪些模块调用：`RiskPipeline`，后续由新单风控流水线组合。
- 调用了哪些模块：`RiskConfig::symbol_limits`、`trading_common` 命令与决策契约。

## 修改注意事项

- 涨跌停边界为闭区间，边界价允许通过，超出 1 tick 必须拒绝。
- 限价/IOC/FOK 价格必须为正且按 `tick_size` 对齐。
- 市价单价格必须为 0，通过的 `risk_price` 必须设置为涨停价。
- 未配置标的必须 Fail-Closed，不得回退到无价格边界模式。
- 撤单命令不经过价格笼子分支。
