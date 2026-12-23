# RiskGate 根模块

## 负责功能

`riskgate` 是盘前风控网关的根 CMake 目标。当前已完成 Phase 0 工程骨架、
Phase 1 原语、F2.1 规则流水线、F2.2 涨跌停价格边界、F2.3 自成交防范以及
F2.4 速率限制与撤单比、F2.5 资金与持仓预冻结，以及 F3.1 账户成交结算与
撤单解冻、F3.2 多分片 `RiskGateway` 与 MatchCore MPSC 入口对接，以及
F3.3 MatchCore Egress 回报适配、F4.1 冷启动账户与冻结状态灌入，以及
F4.2 编译期规则链与虚函数列表派发基准。

规则派发基准的完整环境、原始输出和复跑记录见
[2026-12-09 RiskPipeline 规则派发对比测试](benchmarks/20261209-pipeline-dispatch.md)
与 [2026-12-15 RiskPipeline 原地修改基准](benchmarks/20261215-f21-pipeline-inplace.md)。

## 调用关系

- 被哪些模块调用：联动层创建 `RiskGateway`；OmsLedger 提交
  `RiskOrderRequest` 并消费 `RiskDecision`；MatchCore Egress 调用
  `MatchCoreEventAdapter` 分发回报。
- 调用了哪些模块：公共交易契约和定点价格工具来自
  `trading_common::trading_common`。

## 修改注意事项

- 保持 C++20，并继续通过 `riskgate::riskgate` 暴露公共依赖。
- `RISKGATE_ENABLE_ASAN` 与 `RISKGATE_ENABLE_TSAN` 不能同时开启。
- 新增业务模块时按 `common`、`rules`、`account`、`gateway` 分层，避免
  反向依赖。
- 公共交易类型必须复用 `trading_common`，不得在 RiskGate 内重复定义。
- 手续费费率由 OmsLedger 在接单时固化并随 `RiskOrderRequest` 传入；
  MatchCore/Egress 和原始 `TradeEvent` 不携带手续费。
- 配置热路径通过 `DoubleBuffer::ReadGuard` 读取；KV 持久化只允许在低频
  配置控制面执行。
- `RiskGateway` 按 `account_id % M` 路由请求，同一账户只能由单个分片线程
  修改。
- `LoadInitialState()` 必须在分片启动前完成；快照校验失败时不得发布部分
  账户状态。
