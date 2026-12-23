# RecoveryOrchestrator

## 负责功能

`RecoveryOrchestrator` 在外部接单闸门打开前，按固定顺序恢复 TradeBridge：

1. 并行探活 RaftPD、KV-store、RaftProxy，并验证订单号、成交号段可分配；
2. 使用 `oms::StateExporter` 导出权威账本，灌入 RiskGate；
3. 使用 `matchcore::RecoveryLoader` 逐标的加载快照与 WAL；
4. 安装恢复后的订单簿、订单定序起点和行情起点，最后启动运行时接单。

## 对外接口

- `Recover(symbols)`：执行一次完整恢复；返回失败阶段、失败原因、账户数、
  标的数以及下一订单定序号和下一行情序号。
- `RecoveryHealthChecks`：注入三个存储组件的探活函数。生产适配层应给每个
  探针设置 RPC 超时。
- `TradingRuntime::LoadRecoveredAccounts()`：启动前批量安装 OMS 账户状态。
- `TradingRuntime::RecoverMatchState()`：启动前加载单标的快照和 WAL。
- `TradingRuntime::CommitRecovery()`：统一安装全部恢复结果，并重建序号的
  起始位置。

## 调用关系

- 被哪些模块调用：TradeBridge 进程入口。
- 调用了哪些模块：OMS `StateExporter`、RiskGate `LoadInitialState()`、
  MatchCore `RecoveryLoader`、`TradingRuntime` 和 RaftPD `IdAllocator`。
- 输出给哪些模块：运行时使用恢复账户和订单簿启动，FeedHub 获得恢复后的
  初始 L2 镜像。

## 阶段与失败行为

- 三个阶段探针通过 `std::latch` 同步，全部健康后才读取持久化状态。
- 号段检查分别调用订单号分配器和成交号分配器；每次探测消耗一个最小号段，
  允许全局序列出现空洞，但能在接单前确认持久化号段可用。
- OMS、MatchCore 或运行时启动失败时立即返回，`IsRunning()` 保持 `false`。
- 恢复流程每个实例只允许执行一次，避免失败后带着部分状态重试。
- 恢复后的首个 Egress 行情号紧接初始快照帧，不从快照起始号重新发送。

## 修改注意事项

- 健康探针必须有超时，不能无限阻塞恢复主流程。
- `LoadRecoveredAccounts()`、`RecoverMatchState()` 和
  `CommitRecovery()` 只能在 `Start()` 前调用。
- 新增恢复状态时必须同时续接命令定序号、行情序号和对应持久化键空间。
- 初始快照安装失败时不得打开接单闸门，也不得保留部分恢复订单簿。
