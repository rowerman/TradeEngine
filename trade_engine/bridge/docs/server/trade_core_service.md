# 交易核心常驻服务

## 负责功能

`tradecore_server` 独立连接已经运行的 Raft 存储侧，保持交易链路常驻，并
通过 RPC 暴露 OmsLedger 派单和状态查询。

## 调用关系

- 上游：`trade_core_cli` 或其他 RPC 客户端、`trading_service.sh`。
- 下游：RaftProxy/PD/KV 事务工厂、OmsLedger、RiskGate、MatchCore、
  FeedHub。
- 连接配置：只读取存储侧发布的 `interfaces.conf`。

## 生命周期

1. 读取交易服务和存储接口配置，地址缺失或冲突时直接失败。
2. 探活 RaftPD、RaftKV 和 RaftProxy，并初始化真实 RaftProxy 事务工厂。
3. 将本地风控业务配置写入 `rg/cfg/risk_rules`，读回校验后继续。
4. 恢复 OMS 与 MatchCore 状态，打开 `TradingRuntime` 接单闸门。
5. 注册派单和状态 RPC，进入 `RUNNING`。

收到 `SIGINT` 或 `SIGTERM` 后关闭接单、停止 RPC 监听、排空派单执行队列并
关闭交易运行时。存储依赖在运行期不可用时，状态机转为 `DEGRADED`，拒绝
新订单；该状态不会自动恢复为 `RUNNING`，必须重启交易核心重新执行恢复。

## 修改注意

- 派单必须复用 `TradingRuntime::Submit` 和 OmsLedger 现有流水线。
- 连接参数不得写入 KV；KV 只承载风控等业务配置。
- RPC 回调不得阻塞 EventLoop，派单结果由有界执行队列等待并回传。
- 关闭服务必须先关闭接单和监听，再排空队列，最后关闭运行时。
