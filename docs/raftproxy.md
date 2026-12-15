# RaftProxy

`RaftProxy` 是 `TradeEngine` 内面向 RaftKV 与 RaftPD 的接入网关和事务协调模块。

## 负责功能

- 通过 RESP 协议向交易模块提供 KV 和事务入口。
- 从 RaftPD 获取 Region 路由与全局时间戳，并把请求转发给对应 RaftKV 节点。
- 实现 MVCC 快照、跨 Region 事务协调、锁解析和故障恢复。
- 提供可链接的 `raftproxy_txn` 客户端及完整集群压测脚本。

## 依赖关系

- 调用同级 `RaftPD` 的路由和时间戳 RPC，调用同级 `RaftKV` 的数据与控制 RPC。
- `OmsLedger` 链接其事务客户端，`FeedHub` 和 `MatchEngine` 的适配器可调用其
  KV 能力，`bridge` 启动和探活 Proxy 服务。
- 通过 CMake 外部构建目标向 `RaftKV` 获取公共库，不静态复制 RaftKV 实现。

## 修改注意事项

- RESP 兼容性、锁格式、事务状态机和恢复顺序属于持久化契约，修改时同步核对
  `OmsLedger` 的账本写入流程。
- Region 缓存刷新、PD 换主和 KV Leader 切换必须保持重试幂等，不能只处理成功路径。
- 路径默认按同级 `RaftKV`、`RaftPD` 解析；单独构建时应通过 CMake 变量指定目录。
