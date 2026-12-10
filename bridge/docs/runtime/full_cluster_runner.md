# FullClusterRunner

## 负责功能

`tradebridge_cluster` 是 F3.2 的一键联调入口，配合
`scripts/run_full_trading_cluster.sh` 完成以下流程：

1. 拉起 3 节点 RaftPD、3 节点 RaftKV、KV Agent 和 RaftProxy；
2. 从本地 DuckDB 读取 A 股日线并生成 RiskGate 涨跌停配置；
3. 通过 RaftPD `AllocId` 提供订单号和成交号；
4. 使用 `RecoveryOrchestrator` 探活 RaftPD、RaftKV、RaftProxy 并启动
   `TradingRuntime`；
5. 执行限价卖出与市价买入配对订单，停机后运行四项不变量审计；
6. 将指标写入 `results/20261210-6.json`。

## 调用关系

- 被哪些模块调用：`run_full_trading_cluster.sh`。
- 调用了哪些模块：AShareReplayDriver、RecoveryOrchestrator、
  TradingRuntime、SystemInvariantAuditor、RaftPD RPC。
- 外部依赖：RaftPD、RaftKV、RaftProxy 二进制和本地 DuckDB。

## 运行模式

正常联调使用确定性内存账本适配器承载 4 个交易模块，避免把 F3.3 的
故障恢复语义混进 F3.2。RaftPD 号段、三路存储探活和 Proxy 就绪检查均连接
真实集群；账本恢复、撮合恢复和跨模块审计仍走正式接口。

## 修改注意事项

- `--orders` 必须为不小于 2 的偶数，订单按卖出、买入配对执行。
- RaftPD 地址列表用于号段分配；Proxy 地址用于就绪探针。
- 结果文件只在四项不变量全部通过时报告 `PASS`。
- 修改默认端口时同步更新数据目录隔离和脚本探活。
- 故障注入、Leader `kill -9` 和交易进程重启属于 F3.3，不在本入口内执行。
