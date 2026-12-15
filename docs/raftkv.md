# RaftKV

`RaftKV` 是 `TradeEngine` 内的分布式键值存储模块，为交易账户、订单和快照提供
强一致持久化能力。

## 负责功能

- 基于 Raft 维护多副本复制、Leader 选举、快照和成员变更。
- 提供 Put、Delete、Get、Scan、条件写与同 Region 批量写接口。
- 提供 LSM-Tree 存储、WAL、SSTable、Compaction 和节点恢复。
- 提供客户端 SDK、服务端、CLI、压测工具及故障演练脚本。

## 依赖关系

- `RaftPD` 的 KV Agent 通过 RaftKV RPC 查询节点状态并下发成员变更。
- `RaftProxy`、`MatchEngine`、`FeedHub` 和 `OmsLedger` 的适配层调用 RaftKV
  客户端或静态库。
- 被 `bridge` 的完整集群启动、恢复和混沌脚本直接启动与探活。
- `RaftKV` 不依赖 `TradeEngine` 的四个交易业务模块。

## 修改注意事项

- RPC、状态机命令和幂等字段属于跨模块协议，修改时必须同步客户端与集群脚本。
- 写请求重试依赖 `client_id + seq_num` 去重；改变持久化格式时必须保证旧数据可恢复。
- `RaftKV` 与 `RaftPD`、`RaftProxy` 通过同级目录协作，路径变更时同步检查
  `RaftPD` 和 `RaftProxy` 的默认源码目录。
- 每个节点必须独占数据目录和监听端口，重启时继续使用原数据目录。
