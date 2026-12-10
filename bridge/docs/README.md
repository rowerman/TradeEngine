# TradeBridge 模块文档

- [TradingRuntime](runtime/trading_runtime.md)：四业务模块的进程内接线、线程启停和
  回报闭环。
- [RecoveryOrchestrator](runtime/recovery_orchestrator.md)：按存储探活、OMS 恢复、
  撮合恢复和接单放行的顺序完成启动恢复。
- [FullClusterRunner](runtime/full_cluster_runner.md)：一键启动完整依赖集群并
  执行 1 万笔订单和日终不变量审计。
- [FullClusterChaos](runtime/full_cluster_chaos.md)：执行 RaftKV Leader
  `kill -9`、TradeBridge 进程崩溃重启和三轮联合不变量审计。
- [FeedBridge](runtime/feed_bridge.md)：把 Egress 行情帧送入 FeedHub，支持
  进程内、本地回环 TCP 和 UDP 回放。
- [AShareReplayDriver](replay/ashare_replay_driver.md)：从 DuckDB A 股日线生成
  涨跌停风控配置和混合订单流。
- [SystemInvariantAuditor](audit/system_invariant_auditor.md)：校验资金、持仓、
  L2 镜像和三方成交量不变量。

联调执行结果保存在 `results/`，每次结果包含机器可读指标和逐笔指令结果，
便于后续回归对照。
