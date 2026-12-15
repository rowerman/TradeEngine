# 交易核心与 Raft 存储独立启动

Raft 存储侧和交易核心使用两个独立管理入口，启动顺序不由同一个脚本硬编码：

```bash
# 终端或服务管理器一：启动存储侧
TradeEngine/RaftProxy/scripts/storage_service.sh start

# 终端或服务管理器二：连接存储侧并启动交易核心
TradeEngine/bridge/scripts/trading_service.sh start
```

交易核心配置文件是 `config/trading_service.conf`。其中
`storage_interface` 指向存储侧发布的 `interfaces.conf`，PD、KV 和 Proxy
地址不在交易配置中重复维护。`listen_ip` 和 `listen_port` 是派单与状态
RPC 的监听地址。

交易核心启动后依次执行存储探活、业务配置写入 KV、OMS/MatchCore 恢复和
接单放行。当前业务配置为 `RiskConfig`，写入既有键 `rg/cfg/risk_rules`，
并使用 `ConfigKvStore` 的二进制格式和 CRC 校验。连接地址、数据库路径和
监听参数不会写入 KV，避免形成“先找到存储才能读取存储连接配置”的循环依赖。

```bash
TradeEngine/bridge/scripts/trading_service.sh validate
TradeEngine/bridge/scripts/trading_service.sh start
TradeEngine/bridge/scripts/trading_service.sh status
TradeEngine/bridge/scripts/trading_service.sh stop
TradeEngine/bridge/scripts/trading_service.sh restart
```

停止交易核心不会停止 Raft 存储。存储运行中不可用时，交易核心保持在
`DEGRADED` 状态并关闭接单闸门；重新启动交易核心后才会重新执行恢复流程。

## 派单与状态接口

接口使用 RaftKV 既有的 Protobuf 帧 RPC，方法编号为 401（派单）和
402（状态查询）。`trade_core_cli` 是简单客户端：

```bash
./build-integrated/trade_core_cli \
  --endpoint=127.0.0.1:36380 status

./build-integrated/trade_core_cli \
  --endpoint=127.0.0.1:36380 submit \
  --client-order-id=order-1 --req-id=1 \
  --account-id=1 --symbol-id=7 --side=BUY \
  --order-type=LIMIT --price=90000 --qty=100
```

派单直接映射到 OmsLedger 的 `OrderSubmitRequest`，不另建业务校验或幂等逻辑。
响应返回 `accepted`、流水线状态、订单号、风控批准结果、拒绝原因和幂等复用
标记。状态查询返回服务状态、接单闸门、存储健康、业务配置写入状态、配置版本
和运行统计。
