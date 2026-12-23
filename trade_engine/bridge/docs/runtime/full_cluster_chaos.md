# FullClusterChaos

## 负责功能

F3.3 混沌演练在真实 RaftPD、RaftKV 和 RaftProxy 就绪后执行两阶段交易：

1. Stage 1 使用真实 RaftProxy 事务账本执行前半订单；到达故障点后等待
   RaftKV Leader 被 `SIGKILL`，新 Leader 选举完成再继续。
2. Stage 1 完成不少于两次撮合快照并确认账本已清算到当前成交后写入
   `process-crash-ready`，随后由脚本对 TradeBridge 执行 `SIGKILL`。
3. Stage 2 在新 TradeBridge 进程中通过 `RecoveryOrchestrator` 恢复 OMS
   账户和 MatchCore 快照/WAL，完成剩余订单。
4. 停机后执行 INV-1 至 INV-4 和 `EodReconciler`，每轮结果独立落盘。

## 调用关系

- 被哪些模块调用：`scripts/run_full_cluster_chaos.sh`。
- 调用了哪些模块：`tradebridge_cluster`、`TradingRuntime`、
  `RecoveryOrchestrator`、`SystemInvariantAuditor`、`EodReconciler`、
  RaftPD 号段分配和 RaftProxy 事务客户端。
- 外部依赖：3 节点 RaftPD、3 节点 RaftKV、KV Agent、RaftProxy 和 DuckDB。

## 关键接口

- `TradingRuntimeOptions::match_snapshot_backend`：可选的撮合快照后端。
- `TradingRuntimeOptions::match_snapshot_interval`：每个分片的快照命令间隔。
- `--chaos-stage1`：执行 Leader 故障屏障和进程崩溃屏障。
- `--chaos-stage2`：从持久化 OMS/MatchCore 状态恢复并完成订单。

## 修改注意

- `match_snapshot_backend` 与 `match_snapshot_interval` 必须同时设置；正常
  F1-F3.2 路径不启用撮合持久化。
- 进程崩溃前必须同时确认撮合 WAL、快照、OMS 回报和账本成交量已到达屏障，
  否则会截断最后一笔已撮合但未清算的成交。
- RaftKV 使用 `scripts/chaos-raftkv.conf` 的 800-1200 ms 选举窗口，避免默认
  短窗口在高事务负载下频繁切主。
- Stage 2 的 KV 探活必须指向未被强杀的节点。
- `results/` 中每次运行均保留日志、PID、各轮 JSON 和阶段屏障内容。
