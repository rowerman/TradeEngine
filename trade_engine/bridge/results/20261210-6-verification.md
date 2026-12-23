# Phase 3 / F3.2 联调验证

## 命令

```bash
scripts/run_full_trading_cluster.sh
```

脚本启动 3 节点 RaftPD、3 节点 RaftKV、KV Agent、RaftProxy 和
`tradebridge_cluster`，读取默认 DuckDB A 股日线后执行 10,000 笔配对订单。

## 验收结果

- 提交订单：10,000
- 接收订单：10,000
- 成交笔数：5,000
- 恢复账户：2
- 恢复标的：1
- 风控决策：10,000
- OMS 回报：15,000
- OMS 派发失败：0
- 行情帧：15,002
- 行情成交帧：5,000
- 行情缺口/覆盖：0 / 0
- INV-1 资金守恒：通过
- INV-2 持仓守恒：通过
- INV-3 L2 镜像一致：通过
- INV-4 三方成交量一致：通过
- 最终结果：PASS

## 落盘文件

- `results/20261210-6.json`
- `results/full-cluster.srS1f2/work/report.txt`
- `results/full-cluster.srS1f2/logs/`

本轮运行目录已确认清理全部 RaftPD、RaftKV、KV Agent、RaftProxy 和
TradeBridge 进程。

## 受影响回归

```bash
ctest --test-dir build --output-on-failure \
  -R 'trading_runtime_test|recovery_orchestrator_test|ashare_replay_driver_test|system_invariant_auditor_test'
```

4/4 测试通过，总耗时 11.75 秒。
