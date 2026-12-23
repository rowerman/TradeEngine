# Phase 3 / F3.3 验证结果

## 实现验证

真实集群两阶段入口已贯通以下路径：

1. Stage 1 通过 RaftProxy 事务账本执行交易；
2. 交易到 Leader 故障点时强杀当前 RaftKV Leader，等待新 Leader 后继续；
3. 撮合完成多次 WAL/快照，并确认 OMS 回报和成交清算落账；
4. 对 TradeBridge 执行 `SIGKILL`；
5. Stage 2 新进程通过 `RecoveryOrchestrator` 恢复 OMS 账户和 MatchCore
   快照/WAL，完成剩余订单；
6. 停机后执行 INV-1 至 INV-4 与 `EodReconciler`。

## 三轮连续演练

命令：

```bash
scripts/run_full_cluster_chaos.sh \
  --rounds 3 --orders 20 --leader-fault-order 10 \
  --stage1-end 14 --snapshot-interval 5 --no-build
```

结果：

- 3/3 轮通过；
- 每轮强杀 1 个 RaftKV Leader 和 1 个 TradeBridge 进程；
- 每轮恢复 7 笔已清算成交，Stage 2 再完成 3 笔，共 10 笔；
- INV-1 至 INV-4 全部通过；
- EOD 对账 10 笔，全部通过；
- 行情缺口和覆盖均为 0。

落盘：

- `results/full-cluster-chaos-three-rounds/result.json`
- `results/full-cluster-chaos-three-rounds/round-{1,2,3}/result.json`
- `results/full-cluster-chaos-three-rounds/round-{1,2,3}/logs/`

## 扩大规模

命令：

```bash
scripts/run_full_cluster_chaos.sh \
  --rounds 1 --orders 200 --leader-fault-order 100 \
  --stage1-end 140 --snapshot-interval 20 --no-build
```

结果：

- 200 笔订单全部接收，形成 100 笔成交；
- Stage 1 在 140 笔、7 次快照后强杀；
- Stage 2 恢复 70 笔已清算成交并完成剩余 30 笔；
- INV-1 至 INV-4 和 EOD 全部通过；
- 行情缺口/覆盖为 0/0。

落盘：

- `results/full-cluster-chaos-scale/result.json`
- `results/full-cluster-chaos-scale/round-1/result.json`

## Sanitizer

- `full_cluster_chaos_test` 普通构建通过；
- ASan/UBSan 构建通过；
- TSan 构建通过；
- 使用 ASan `tradebridge_cluster` 执行一轮真实集群混沌演练，结果 PASS，
  无 sanitizer 告警；
- ASan 真实集群结果：
  `results/full-cluster-chaos-asan/round-1/result.json`。

## 回归

```bash
ctest --test-dir build --output-on-failure \
  -R 'trading_runtime_test|feed_bridge_test|recovery_orchestrator_test|ashare_replay_driver_test|system_invariant_auditor_test|full_cluster_chaos_test'
```

6/6 通过。F3.2 真实集群 20 笔回归通过，结果保存在
`results/20261210-6-regression.json`。

## 规模说明

脚本默认仍为 3 轮、每轮 10 万笔。当前开发环境真实 RaftProxy 事务账本的
吞吐约为每秒数笔，10 万笔全量运行预计需要数小时，本轮未执行该长时验收；
已执行的 3 轮功能演练和 200 笔扩大规模均通过。
