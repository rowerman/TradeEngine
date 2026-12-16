# RiskRule 与 RiskPipeline

## 负责功能

定义编译期风控规则接口，并按模板参数顺序执行规则。规则输入为
`trading::RiskOrderRequest`，其中包含订单命令和 OmsLedger 固化的费率条款。
流水线只在入口构造一次 `trading::RiskDecision`，各规则原地修改该对象并返回
是否通过；任一规则返回 `false` 后立即停止，后续规则不会执行。

## 调用关系

- 被哪些模块调用：后续 `AccountContext`、`RiskShard` 和 Gateway 风控入口。
- 调用了哪些模块：`RiskConfig` 以及 `trading_common` 的订单请求和决策契约。

## 修改注意事项

- `RiskRule<Rule, Context>` 要求
  `Check(RiskOrderRequest, Context&, RiskConfig&, RiskDecision&)` 返回 `bool`。
- Context 保持模板化；不得在 F2.1 提前耦合尚未实现的 `AccountContext`。
- 规则通过 `std::tuple` 静态保存，热路径不得引入虚函数或动态规则对象。
- `RiskPipeline::Evaluate()` 使用 `MakePassDecision()` 初始化唯一决策对象；
  通过规则不得重新构造或按值返回 `RiskDecision`。
- 拒绝规则必须调用 `RejectInPlace()`，由它统一写入拒绝状态、清零批准数量与
  冻结金额并返回 `false`。
- 通过规则只修改自己负责的字段：`PriceLimitRule` 更新 `risk_price`，
  `BalanceRule` 更新 `frozen_amount`；其余规则不得重复写入整份决策。
- `PriceCageRule` 只校验相对昨收价的有效申报范围；
  `CancelRatioRule` 只校验账户滑动窗口撤单比，两者通过时均不得改写决策
  字段。
- `RiskShard` 的静态顺序为先撤单比、频率与涨跌停边界，再相对价格笼子、
  自成交防范和资金持仓冻结，确保高频无关拒绝尽早短路。
- 独立调用方或非流水线拒绝路径仍可使用 `MakeRejectDecision()`；该辅助函数
  内部复用 `RejectInPlace()`，避免两套拒绝字段语义漂移。
- 规则顺序属于风控语义，新增规则时必须同步短路顺序测试。

## 性能基准

`tests/bench/pipeline_bench.cc` 使用相同规则语义和请求序列，对比编译期
规则链与虚函数规则列表。构建与运行方法及本机结果见
[派发性能基准](pipeline_benchmark.md)。
