# AShareReplayDriver

## 负责功能

`AShareReplayDriver` 从本地 DuckDB 的 `md.daily_bar` 读取指定股票和日期区间，
取每个标的的最新日线作为回放日，并用前一交易日收盘价生成 RiskGate 涨跌停配置。
随后围绕回放日 OHLCV 生成限价、市价、IOC、FOK、撤单和异常订单一组场景。

## 对外接口

- `Load()`：通过 `trading::IDailyBarSource` 读取并校验日线，至少需要两个交易日。
- `BuildRiskConfig()`：生成昨收、上下限和最小价位；主板默认 10%，
  `SH688/689`、`SZ300/301` 默认 20%。
- `ApplyRiskConfig()`：把配置原子更新到 `TradingRuntime` 的 RiskGate 与配置 KV。
- `BuildOrders()`：为每个标的最新日线生成 11 笔场景订单。
- `Replay()`：要求 Runtime 已启动，逐笔提交并汇总接受数、拒绝原因和期望匹配结果。

## 数据源

- 默认数据库：`/home/hanwen/quant/data/databases/quant.duckdb`。
- 生产读取复用 FeedHub 的 `DuckDbDailyBarSource`，查询只读且日期为闭区间。
- 驱动只依赖 `trading::IDailyBarSource` 公共端口，单元测试使用内存实现。
- DuckDB 日线没有单独暴露昨收字段，驱动使用同一标的查询区间内前一条日线的
  `close` 作为回放日 `prev_close`。

## 合成场景

每个标的最新日线依次生成：

1. 合法限价卖单与市价买单；
2. 合法限价买单及其撤单；
3. IOC 卖单；
4. FOK 流动性卖单与 FOK 买单；
5. 同账户自成交卖单与交叉买单；
6. 高于涨停价的买单；
7. 零资金账户的买单。

单笔模拟数量按当日成交量缩放，限制在 100 至 10,000 股之间。执行结果中，
合法场景期望 `kAccepted`，三个异常场景分别期望 `kSelfTrade`、
`kPriceOutsideLimit` 和 `kInsufficientFunds`。

## 调用关系

- 被哪些模块调用：后续日线仿真命令、测试和联合验收入口。
- 调用了哪些模块：`trading_common` 日线端口、FeedHub DuckDB 适配器、
  `TradingRuntime`、OmsLedger 和 RiskGate。
- 状态约束：调用 `Replay()` 前必须启动 Runtime，并注册买、卖、自成交和零资金
  四个账户；自成交账户同时需要资金和持仓。

## 联调结果

F2.1 真实读取 `SH600000` 截至 2026-09-30 的 DuckDB 日线并生成风险配置。
端到端生成 11 笔订单，8 笔正常接收，3 笔分别由 RiskGate 返回自成交、超涨停和
余额不足。结果保存在 `results/20261210-3-*.json`。
