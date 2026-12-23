# StateExporter 启动状态导出

## 负责功能

`StateExporter` 在接单闸门打开前，从一个 RaftProxy MVCC 读快照恢复权威
账本，并构造 `riskgate::AccountInitialState`：

- 扫描 `oms/acct/`，解码账户余额和逐标的持仓；
- 扫描 `oms/ord/`，只导出 `Working` 订单，忽略全部终态订单；
- 由 `cum_qty + leaves_qty` 恢复原始委托数量；
- 按保守费率重算买单纯冻结手续费；
- 校验挂单冻结额与账户余额、持仓冻结量完全一致；
- 按 `account_id` 排序返回可批量灌入 `RiskGateway::LoadInitialState()`
  的账户快照。

## 调用关系

- 被哪些模块调用：TradeBridge 启动恢复流程。
- 调用了哪些模块：`LedgerTransactionFactory`、`LedgerTransaction`、
  账本记录编解码和 RiskGate 初始状态类型。
- 输出由 `RiskGateway::LoadInitialState()` 消费。

## 错误处理

- 开启事务或扫描遇到 Leader 切换、超时等错误时，重新开启事务并重试整次
  导出。
- 任一 Key 非法、记录损坏、账户缺失、订单数量非法或冻结聚合不一致时，
  返回失败且不发布部分账户。
- 成功结果只包含已经完全通过校验的账户列表。

## 修改注意事项

- 导出过程中不能放宽“冻结额必须由 Working 订单完整解释”的约束。
- 买卖方向必须沿用账本记录，不能根据事故后状态重新推断。
- 新增账本 Key 类型时要同步更新账户前缀解析或明确忽略规则。
- 平均成本和限流、STP 运行期状态的单位与恢复口径需单独评审。
