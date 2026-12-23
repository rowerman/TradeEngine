# PriceCageRule 相对昨收价价格笼子

## 负责功能

按照 `RiskConfig::price_cage_ratio_bps` 和标的 `prev_close_price`，限制
限价、IOC 与 FOK 订单的申报价格落在昨收价的对称闭区间内。

## 调用关系

- 被哪些模块调用：`RiskShard` 的静态 `RiskPipeline`。
- 调用了哪些模块：`RiskConfig::symbol_limits`、整数定点价格和
  `RiskDecision` 契约。
- 上游配置由 `ConfigKvStore` 在持久化成功后发布到
  `DoubleBuffer<RiskConfig>`，规则只使用本次流水线持有的配置快照。

## 修改注意事项

- 上下边界均采用 `price * 10000` 与
  `prev_close_price * (10000 ± ratio)` 的精确整数比较，不使用浮点数和提前
  取整。
- 笼子比例合法范围为 `0..10000` BPS，默认 200 BPS。
- 市价单没有申报限价，撤单没有待校验的新价格，两者由本规则直接放行；
  市价单保守风险价仍由 `PriceLimitRule` 设置。
- 标的不存在时 Fail-Closed；昨收价或比例非法时返回
  `kSystemUnavailable`。
- 通过时不写入 `RiskDecision` 任何字段；拒绝必须复用
  `RejectInPlace()`。
