# 存储侧独立运行

`config/storage.conf` 是 Raft 存储侧拓扑的唯一来源。它定义 PD、KV 节点、
Voter、Proxy 监听地址和组件配置文件位置；`raftkv.conf`、`raftpd.conf`、
`raftproxy.conf`、`kv-agent.conf` 只保存组件内部参数。

```bash
./scripts/storage_service.sh build
./scripts/storage_service.sh validate
./scripts/storage_service.sh plan
./scripts/storage_service.sh start
./scripts/storage_service.sh status
./scripts/storage_service.sh stop
```

启动脚本不启动交易侧进程。PD 和 KV 就绪、Agent 已运行且 Proxy 可读写后，
脚本原子生成 `var/storage/interfaces.conf`：

```text
schema_version=1
cluster_id=raft-local
interface_revision=...
pd_endpoints=...
kv_endpoints=...
proxy_endpoint=...
```

交易侧只读取该文件中的客户端连接字段，不依赖存储侧的数据目录或组件调优
配置。停止存储侧时按 Proxy、Agent、KV、PD 的逆序关闭，并删除接口文件。

脚本只根据 PID 文件、进程启动参数和数据目录确认归属，不会按进程名终止其他
实例。配置拓扑变化时，已有数据目录会拒绝复用，需要人工迁移或清理数据。
