# TradingRuntime

## 负责功能

`TradingRuntime` 将四个业务模块组装为一条进程内交易链路：

```text
外部请求
  -> OMS OrderCoroPipeline
  -> RiskGate 4 个账户分片
  -> MatchCore MPSC / Sequencer
  -> 4 个 MatchingShard
  -> EgressRouter
  -> RiskGate 回报分片 / OMS ReportDispatcher / FeedHub 广播总线
```

运行时负责：

- 在启动前注册账户资金与持仓；
- 在启动前安装 OMS 恢复账户、MatchCore 快照/WAL 和连续序号；
- 启动 OMS 回报、风控决策、定序、撮合、Egress 和 FeedHub 消费线程；
- 通过可配置的 `FeedBridge` 选择进程内、本地回环 TCP 或 UDP 行情传输；
- 通过 `PersistenceMode` 在 Strong-Sync 与 Fast-Journal 两种 Working
  持久化模式间切换；
- 通过 `std::future` 返回每笔 OMS 协程的最终处理结果；
- 停机时先停止接单并等待在途协程，再按上游到下游顺序排空队列；
- 维护风控、OMS 回报、行情帧、缺口和最终 L2 盘口统计。

## 对外接口

- `RegisterAccount()`、`SetAvailablePosition()`：启动前初始化 RiskGate 内存状态。
- `LoadRecoveredAccounts()`：启动前批量安装 OMS 导出的权威账户状态。
- `RecoverMatchState()`：启动前加载单标的订单簿、快照世代和 WAL 位点。
- `CommitRecovery()`：安装全部恢复结果，续接订单定序号与行情序号。
- `RecoveryCursor()`：读取恢复后的下一订单定序号和下一行情序号。
- `Start()`：一次性启动全部线程；失败或重复启动返回 `false`。
- `UpdateRiskConfig()`：原子更新 RiskGate 内存配置并写入配置 KV。
- `TransitionSession()`：按相邻顺序切换撮合时段，并向全部 MatchingShard
  广播控制命令。
- `ExecuteCallAuction()`：仅在开盘或收盘竞价阶段执行指定标的竞价，同步等待
  目标分片返回平衡价和成交量。
- `session_phase()`：读取运行时当前交易时段。
- `Submit()`：提交新单或撤单，返回 `std::future<OrderPipelineResult>`。
- `Shutdown()`：停止接单、排空链路并回收线程；重复调用安全。
- `WaitForPersistence()`：等待调用时已发布的 Fast-Journal 记录全部落盘。
- `Stats()`：读取各环节累计事件数和行情连续性指标。
- `GetL2Snapshot()`：读取 FeedHub 当前 Top-N 盘口副本。
- `CaptureAuditSnapshot()`：Runtime 停机后导出账户、两套 L2 和两路成交量。
- `TradingRuntimeOptions::initial_session_phase`：指定撮合初始时段，默认
  `kContinuous` 保持普通接单兼容；完整交易日回放必须设为 `kPreOpen`。
- `TradingRuntimeOptions::feed_transport`：选择行情桥接模式，默认进程内运行。
- `TradingRuntimeOptions::persistence_mode`：默认 `kStrongSync`；设为
  `kFastJournal` 时使用 `fast_journal` 配置打开 SHM 日志并启动异步落盘线程。
- `TradingRuntimeStats`：除链路计数外，还返回日志追加数、异步批次数、
  已持久化订单数和异步失败状态。

## 调用关系

- 被哪些模块调用：后续回放驱动、命令行入口或联调测试。
- 调用了哪些模块：`trading_common`、OmsLedger、RiskGate、MatchCore 和
  FeedHub。
- 持久化边界：Strong-Sync 直接等待 `OrderWorkingStore`；Fast-Journal
  先把固定布局的 `WorkingOrderCommit` 写入 SHM 日志，再由
  `AsyncPersistenceWorker` 批量提交同一存储接口。成交与回报继续通过
  `ReportTransactionSink` 提交。

## 启停约束

- 账户和持仓必须在 `Start()` 前注册。
- 恢复接口同样只能在 `Start()` 前调用；恢复提交时重建核心流水线并使用恢复
  位点作为起点。
- 初始 L2 快照在启动前直接安装到 FeedHub 镜像；首个实时行情帧从最后一个
  快照帧之后继续。
- 所有已提交请求必须等待 future 完成后才能调用 `Shutdown()`；运行时据此确认
  风控协程已结束。
- Fast-Journal 后台线程在开放接单前启动；停机时先等待所有 OMS 协程完成，
  再排空日志并停止 worker。
- 停机顺序为：停止接单和风控请求，排空异步日志，再排空 Sequencer、
  MatchingShard、Egress，最后停止 RiskGate 回报处理、OMS 回报和 FeedHub
  消费。
- MatchingShard 线程退出后必须补处理输入队列残留命令，避免 future 完成后
  最后一笔命令尚未撮合就被停机截断。
- `TradingRuntime` 只能启动一次，未实现原地重启。
- 恢复失败时接单闸门保持关闭；不得用失败实例继续接单。

## 联调结果

F1.1 端到端测试执行 100 笔限价、市价、IOC、FOK 和撤单指令，并把逐笔结果与
汇总指标写入 `results/20261210-1.json`。普通构建、ASan 和 TSan 执行结论
记录在 `results/20261210-1-verification.md`。

F4.3 测试在相同 256 笔订单与 2ms 存储延迟下对比两种模式，校验日志追加、
批量落盘、持久化数量与内存盘口一致。结果写入
`results/20261217-f43.json`。

## 修改注意事项

- 修改队列容量时同步检查背压、Egress 队列类型和停机排空逻辑。
- `ReportDispatcher` 的订单注册与派发由同一把运行时锁串行化，不能绕过。
- FeedHub 消费线程依赖 Egress 的全局连续 `feed_seq_num`，不能重新编号。
- 时段切换和集合竞价控制命令与订单共用 Sequencer 队列，保证盘前挂单先于
  开盘竞价、连续订单先于收盘竞价。
- 本地 Egress 的集合竞价帧允许短暂交叉，FeedHub 消费必须使用权威增量入口；
  外部不可信帧仍走严格非交叉校验。
- 网络回放只承载 Egress 当前的 L2 更新和成交帧，`snapshot_id` 非零的恢复
  快照不能在回环协议中静默丢失。
- 新增外部线程时必须纳入 `Shutdown()`，并保证先停止生产者再停止消费者。
- Fast-Journal 只能由单线程追加，日志重启时从仍保留的窗口重放；下游
  `OrderWorkingStore` 必须保持按订单号幂等。
