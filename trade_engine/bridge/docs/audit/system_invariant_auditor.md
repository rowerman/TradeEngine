# SystemInvariantAuditor

## 负责功能

`SystemInvariantAuditor` 在交易运行时停止并排空队列后，用同一次终态采集结果
校验四项跨模块不变量：

- INV-1：账户可用资金加冻结资金，再加平台手续费，等于初始入金；RiskGate
  内存资金与 OMS 账本一致。
- INV-2：每个标的全账户可用加冻结持仓等于初始持仓；RiskGate 与 OMS
  逐账户持仓一致。
- INV-3：FeedHub Top-10 L2 镜像与 MatchCore 订单簿的价格、数量、订单数一致。
- INV-4：OMS 成交记录、FeedHub 成交帧和 MatchCore Egress 的分标的成交量一致。

## 快照结构

- `AuditAccountSnapshot`：账户资金及按标的拆分的持仓。
- `TradingRuntimeAuditSnapshot`：RiskGate 账户、两套 L2、两路成交量。
- `OmsLedgerAuditSnapshot`：OMS 账户持仓、手续费和分标的成交量。
- `SystemAuditInput`：初始账户、Runtime 快照和 OMS 账本快照。

`SystemAuditReport` 分开返回 INV-1 至 INV-4 的通过状态和首个失败明细，
`ok()` 仅在四项全部通过时为真。

## 对外接口

- `CaptureLedger()`：只读扫描 `oms/acct/` 和 `oms/trd/`，解析账户、持仓、
  手续费和成交量；任一记录损坏、重复或缺少账户余额时返回空。
- `Audit()`：比较账户集合、资金、持仓、Top-10 档位和分标的成交量。
- `TradingRuntime::CaptureAuditSnapshot()`：仅允许 Runtime 停机后调用。

## Runtime 采集

- RiskGate 账户从已注册账户表恢复，并读取 RiskConfig 中全部标的持仓。
- MatchCore 盘口从各 MatchingShard 的终态订单簿导出。
- MatchCore 成交量在 Egress 到 OMS 的回报入口累计。
- FeedHub 成交量在成交行情帧进入 L2/K 线消费者时累计。
- 所有线程停止后读取，避免审计过程与交易热路径并发。

## 联调结果

普通和 ASan/UBSan 构建各执行 10 万笔订单，产生 5 万笔成交，四项不变量全部
通过。TSan 使用 2,000 笔订单验证 Runtime 快照采集与审计并发路径，四项全部
通过。结果保存在 `results/20261210-4-*`。

F3.4 完整交易日回放进一步覆盖盘前、开收盘集合竞价、连续竞价和闭市，资金
守恒、持仓守恒、L2 镜像及 OMS/FeedHub/MatchCore 成交量一致性全部通过。
结果保存在 `results/20261216-f34.json`。

## 修改注意

- `CaptureAuditSnapshot()` 不能在 Runtime 运行中调用。
- 初始账户快照必须覆盖所有参与交易的账户和配置标的。
- OMS 账本快照与 Runtime 快照应取自交易完全停止后的稳定状态。
- INV-3 只比较 Top-N，恢复场景需要保证两套订单簿在同一快照世代。
