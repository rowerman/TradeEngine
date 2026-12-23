# 20261214-1 联调验证记录

## 独立启动与配置对接

- 单独执行 `Raft/RaftProxy/scripts/storage_service.sh start`，3 个 RaftPD、
  3 个 RaftKV、KV Agent 和 RaftProxy 均进入运行状态。
- 存储侧生成 `var/storage/interfaces.conf`，包含集群标识、接口版本、PD
  地址列表、KV 地址列表和 Proxy 地址。
- 单独执行 `TradeEngine/bridge/scripts/trading_service.sh start`，交易核心
  从接口文件连接存储侧，完成恢复后进入 `RUNNING`。
- 状态查询确认 `config_written=true`、`config_key=rg/cfg/risk_rules`，
  业务配置版本随重启递增，重启后为 `config_version=3`。

## 派单、恢复与降级

- 通过 `trade_core_cli` 提交卖单和市价买单，均返回 `accepted=true`；
  分配订单号 18219 和 18220，状态接口显示风控决策、OMS 回报、行情帧和
  撮合日志计数增加。
- 重复提交相同 `client_order_id` 返回同一订单号和
  `idempotency_reused=true`。
- 运行中停止存储侧后，交易核心保持进程常驻并转为 `DEGRADED`，
  `accepting_orders=false`、`storage_ready=false`。
- 存储侧重新启动后，交易核心仍保持降级状态；重启交易核心后重新恢复为
  `RUNNING`。
- 带业务配置写入的存储集群正常停止并再次启动后，3 个 KV 节点均恢复为
  `running=true`，主节点 `commit=49`、`applied=49`。

## 单元与回归

- `config_file_test`：2/2 通过。
- `server_config_test`：3/3 通过。
- `kv_state_machine_test`：14/14 通过，包含新增的重启去重水位持久化测试。
- `kv_server_test`：3/3 通过。
- `kv_agent_test`：5/5 通过。
- `pd_config_test`：7/7 通过。
- `proxy_config_test`：2/2 通过。
- `pd_client_test`：7/7 通过，包含多 PD 地址轮换测试。
- 原有完整交易脚本以 20 笔订单回归，形成 10 笔成交，INV-1 至 INV-4
  全部通过，结果 `PASS`。
- 所有联调进程均已停止，无残留 RaftPD、RaftKV、Agent、Proxy 或交易核心
  进程。
