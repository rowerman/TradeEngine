# TradeBridge 模块文档

- [TradingRuntime](runtime/trading_runtime.md)：四业务模块的进程内接线、线程启停和
  回报闭环。
- [TransportTraits](runtime/transport_traits.md)：`InProc` 与 `ShmBus`
  部署拓扑的编译期选择。
- [RecoveryOrchestrator](runtime/recovery_orchestrator.md)：按存储探活、OMS 恢复、
  撮合恢复和接单放行的顺序完成启动恢复。
- [FullClusterRunner](runtime/full_cluster_runner.md)：一键启动完整依赖集群并
  执行 1 万笔订单和日终不变量审计。
- [FullClusterChaos](runtime/full_cluster_chaos.md)：执行 RaftKV Leader
  `kill -9`、TradeBridge 进程崩溃重启和三轮联合不变量审计。
- [FeedBridge](runtime/feed_bridge.md)：把 Egress 行情帧送入 FeedHub，支持
  进程内、本地回环 TCP 和 UDP 回放。
- [AShareReplayDriver](replay/ashare_replay_driver.md)：从 DuckDB A 股日线驱动
  盘前、开收盘集合竞价、连续竞价和日终审计的完整交易日回放。
- [SystemInvariantAuditor](audit/system_invariant_auditor.md)：校验资金、持仓、
  L2 镜像和三方成交量不变量。
- [交易核心常驻服务](server/trade_core_service.md)：连接独立运行的 Raft
  存储侧，写入业务配置并提供派单与状态 RPC。
- [独立启动与配置](deployment.md)：存储侧、交易侧的启动顺序、配置归属和
  客户端调用方式。

联调执行结果保存在 `results/`，每次结果包含机器可读指标和逐笔指令结果，
便于后续回归对照。
