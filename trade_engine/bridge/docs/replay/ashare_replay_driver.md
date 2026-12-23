# AShareReplayDriver

## 负责功能

`AShareReplayDriver` 从本地 DuckDB 的 `md.daily_bar` 读取指定股票和日期区间，
取每个标的的最新日线作为回放日，并用前一交易日收盘价生成 RiskGate 涨跌停配置。
随后按真实 A 股交易节奏依次驱动盘前、开盘集合竞价、连续竞价、休市、收盘
集合竞价与闭市。

## 对外接口

- `Load()`：通过 `trading::IDailyBarSource` 读取并校验日线，至少需要两个交易日。
- `BuildRiskConfig()`：生成昨收、上下限、最小价位和覆盖当日 OHLC 偏离的
  价格笼子比例；主板默认 10%，`SH688/689`、`SZ300/301` 默认 20%。
- `ApplyRiskConfig()`：把配置原子更新到 `TradingRuntime` 的 RiskGate 与配置 KV。
- `BuildOrders()`：为每个标的最新日线生成连续竞价阶段的 11 笔场景订单。
- `Replay()`：要求 Runtime 已启动，依次提交盘前、连续、收盘订单并调用集合
  竞价，汇总报单结果、时段迁移和两次竞价结果。

## 数据源

- 默认数据库：`/home/hanwen/quant/data/databases/quant.duckdb`。
- 生产读取复用 FeedHub 的 `DuckDbDailyBarSource`，查询只读且日期为闭区间。
- 驱动只依赖 `trading::IDailyBarSource` 公共端口，单元测试使用内存实现。
- DuckDB 日线没有单独暴露昨收字段，驱动使用同一标的查询区间内前一条日线的
  `close` 作为回放日 `prev_close`。

## 完整交易日

每个标的最新日线按以下顺序执行：

1. `kPreOpen`：提交开盘集合竞价买卖单，只挂入盘口，不触发连续撮合；
2. `kOpeningAuction`：以日线 `Open` 为参考价执行统一价撮合；
3. `kContinuous`：执行原有 11 笔连续竞价混合场景；
   阶段结束前撤销仍挂盘的自成交卖单，避免污染收盘竞价；
4. `kBreak → kClosingAuction`：提交收盘集合竞价订单；
5. 以日线 `Close` 为参考价执行统一价撮合；
6. `kClosed`：停止接单，等待 Runtime 排空后执行系统不变量审计。

开盘竞价买卖量相等；收盘竞价买单量为模拟单量的四倍，用于吸收连续竞价遗留
卖盘并保持平衡价与日线 `Close` 一致。未成交订单留在原订单簿，原价格和定序
不改变。

## 连续竞价场景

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
  `TradingRuntime` 时段控制、OmsLedger 和 RiskGate。
- 状态约束：调用 `Replay()` 前必须启动 Runtime，并注册买、卖、自成交和零资金
  四个账户；自成交账户同时需要资金和持仓。Runtime 必须以
  `initial_session_phase = kPreOpen` 启动，否则相邻时段迁移会失败。

## 联调结果

F3.4 使用完整交易日测试生成 16 笔订单，完成 5 次时段迁移和开收盘两次集合
竞价；资金守恒、持仓守恒、L2 镜像和成交/K 线成交量一致性全部通过。结果
保存在 `results/20261216-f34.json`。

F2.1 原连续竞价验证仍保留在 `ashare_replay_driver_test`，历史结果保存在
`results/20261210-3-*.json`。
