# RaftPD

`RaftPD` 是 `TradeEngine` 内面向 RaftKV 的分布式控制面模块。

## 负责功能

- 维护 Store、Region、副本位置和区间路由等集群元数据。
- 提供全局时间戳和连续 ID 号段分配。
- 执行副本检查、Leader/Region 均衡和 Region 拆分调度。
- 通过 KV Agent 把控制面调度结果转换为 RaftKV 成员变更请求。

## 依赖关系

- 调用同级 `RaftKV` 的 Raft、RPC、状态机和配置基础库，并通过 KV Agent 访问
  RaftKV 服务。
- `RaftProxy` 调用 RaftPD 的 Region 路由、时间戳和元数据 RPC。
- `OmsLedger`、`MatchEngine` 和 `bridge` 通过其接口或二进制使用号段与控制面能力。
- 不依赖四个交易业务模块的实现。

## 修改注意事项

- Region 边界、成员变更和号段分配必须保持单调性及重启恢复语义。
- Protobuf RPC 字段变更必须同步 `RaftKV`、`RaftProxy` 和交易侧调用方。
- 默认把同级目录视为 `RaftKV`；移动模块时同步检查 CMake 缓存变量和启动脚本。
- 调度器修改后应覆盖 Leader 故障、分裂边界和并发号段申请的测试。
