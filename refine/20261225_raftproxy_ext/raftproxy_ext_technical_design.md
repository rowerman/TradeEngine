# RaftProxy 协议增强、管理面与 `te::net` 接入（raftproxy_ext）技术设计文档（Rev 2）

## 1. 项目概述与设计目标

本演进方案面向已有无状态分布式事务代理 `raft_storage/RaftProxy`（**C++20**），在不改动 `RaftKV`/`RaftPD`/`common/net`/`common/coro` 源码的前提下，完成：
1. **接入已有 `common/net`（`te::net`）前端连接层**（默认 `OFF` 开关 `RAFTPROXY_USE_TE_NET`，完整 save/restore CMake sanitizer 参数）；
2. **基于 `te::net::HttpServer` 构建纯只读快照型管理面 HTTP/JSON API**；
3. **解耦 `RespParser` 零拷贝分帧、扩展 RESP 命令（保留既有 `SCAN` 兼容）与顺序屏障并发 Pipeline**；
4. **实现返回完整 `(key, value)` 的轻量只读 `KVQL` 子集**，以及复测已完成 SBO 优化的 `RAFTPROXY_USE_TE_CORO`。

---

## 2. 真实源码接口核对与最小扩展清单

经核对 `raft_storage/RaftProxy` 与 `common/net` 源码，以下既有约束必须纳入本批次设计：
1. **`RespParser` 硬绑定 `raftkv::Buffer`**：`include/raftproxy/protocol/resp_parser.h` 的 `TryParse(raftkv::Buffer*, ...)` 且 `max_bulk_string_bytes` 默认 **512 MB**。**修复**：新增接受 `std::string_view` + 返回 `consumed_bytes` 的零拷贝核心重载（保留 `raftkv::Buffer*` 兼容包装），并显式收紧默认 Bulk 限制（如 16 MiB）。
2. **既有 `SCAN` 契约冲突**：`src/server/command_dispatcher.cc:198` **已存在** `SCAN <start_key> <end_key> <limit>`（4 参数）。**修复**：**完整保留既有 `SCAN` 行为不破坏调用方**；Redis 游标式扫描另起命令名 **`RSCAN cursor [MATCH prefix] [COUNT n]`**。
3. **`ScatterGather::ExecuteScan` 丢弃了 `value`**：`src/server/scatter_gather.cc:176` 只返回 `entry.key`。**修复**：新增 `ExecuteScanEntries(...)` 返回 `std::vector<KvEntry>` 供 `KVQL` 使用，并明确跨页无 `read_ts` 快照语义。
4. **管理面只读快照/计数器缺口**：`RegionCache` 无遍历接口、`CircuitBreaker` 是 `KvBackendClient::Impl` 私有成员、`LockResolver` 无计数器；且 **`te::net::HttpServer::HttpCallback` 是纯同步签名 `void(const HttpRequest&, HttpResponse*)`**（`common/net/include/te/net/http/http_server.h`）。**修复**：
   - 在 Phase 2 前置特性中，显式扩展 `RegionCache`、`KvBackendClient`/`CircuitBreaker`、`LockResolver`、`PdClient` 导出线程安全的只读快照或原子计数器；
   - **`/api/v1/tso` 移除同步 RPC `?refresh=1`**，仅返回后台定时更新的原子缓存值（最近 TSO 与探测延迟），严守管理面零阻塞热路径铁律；
   - `HttpServer` 方法解析仅支持 `GET/POST/HEAD/PUT/DELETE`，其他方法直接回 `400 Bad Request`（验收时精确区分 400 与 405）。
   - 新增独立 CMake 开关 **`RAFTPROXY_ENABLE_ADMIN_HTTP`**（默认 `OFF`）：仅当 `RAFTPROXY_USE_TE_NET OR RAFTPROXY_ENABLE_ADMIN_HTTP` 时才引入 `te::net`，保证 `(OFF, OFF)` 零新依赖。
   - 参照 `RaftProxy/CMakeLists.txt` 接入 `te::coro` 的模式，引入 `te::net` 时 save/restore `TE_NET_ENABLE_{ASAN,TSAN,UBSAN}` 并设 `TE_NET_BUILD_TESTS=OFF`，防止混编冲突。

---

## 3. 整体分层与双 Loop 四步安全停机架构

```text
+-------------------------------------------------------------------+
| 外部客户端 / 运维监控系统                                            |
| - RESP 客户端（redis-cli / Pipeline 压测）                         |
| - HTTP 运维请求（默认绑定 127.0.0.1，纯只读快照）                    |
+-------------------------------------------------------------------+
          | RESP (6379)                        | HTTP/JSON (Admin Port)
          v                                    v
+-----------------------------------+  +----------------------------+
| 前端接入层（可选 RAFTPROXY_USE_TE_NET）|  | AdminHttpServer            |
| - te::net::TcpServer              |  | - te::net::HttpServer      |
| - OnConnection 设 HighWaterMark + |  | - 纯读原子快照/计数器       |
|   WriteComplete 滞回背压          |  |   (零同步 RPC、零热路径锁)  |
+-----------------------------------+  +----------------------------+
          | weak_ptr<FrontendSession> + weak_ptr<LoopAlive> 跨 Loop 桥接
          v
+-------------------------------------------------------------------+
| 后端业务 Loop（既有 raftkv::EventLoop）                             |
| - SessionHandler / ClientSession 全程在此线程创建、执行、析构        |
| - AuthGuard（常量时间比对，覆盖 legacy_net 与 te::net 共享层）      |
| - PipelineDispatcher（顺序屏障：仅连续已鉴权只读命令并发 + 字节上限） |
| - KvqlParser / ExecuteScanEntries / SlowLog                       |
| - CommandExecutor / TxnCoordinator / LockResolver / RegionCache   |
+-------------------------------------------------------------------+
```

### 3.1 四步无 UAF 停机顺序（核心生命期不变量）

1. **停收新流**：前端置原子 `stopping_ = true` 拒绝新连接与新请求；
2. **排空后端**：等待后端在途协程全部完成（`USE_TE_CORO=ON` 使用 `te::coro::AsyncScope::Join()`；**`USE_TE_CORO=OFF` 使用统一轻量在途任务计数器 + drain 回调**，因自研协程栈无 `AsyncScope`！此阶段前端 `te::net::EventLoop` 必须存活，且后端回调仅持 `std::weak_ptr<FrontendSession>` 与 `std::weak_ptr<LoopAlive>`，严禁裸捕获 `te::net::TcpConnectionPtr` 或 `EventLoop*`）；
3. **停后端 Loop**：确认在途协程清空后关闭并销毁 `raftkv::EventLoop`（**所有 `ClientSession` / `SessionHandler` 全程只在后端 Loop 线程创建、运行、析构**，前端断连仅投递通知事件，绝不跨线程析构）；
4. **毁前端 Loop**：最后销毁前端 `te::net::TcpServer` 与 `te::net::EventLoop`。

---

## 4. Pipeline 顺序屏障与安全治理

- **顺序屏障并发规则（严格只读白名单，防破坏 `ClientSession` 全部事务别名与读己之写）**：
  - 仅当 **已鉴权、非事务态（`session->transaction_active() == false`）且命令位于 `{GET, MGET, PING, INFO}` 严格只读白名单内** 时才允许同连接并发派发（注意 `(USE_TE_NET=ON, USE_TE_CORO=OFF)` 无 `AsyncScope`，此时自动回落为串行 Drain 模式）；
  - 其余**全部命令**（写命令、`MULTI`/`BEGIN`/`EXEC`/`COMMIT`/`DISCARD`/`ROLLBACK`/`AUTH` 及任何未知/新增命令）一律作为**顺序屏障**：等待前序在途排空后串行执行，完成后才放行后续命令；
  - 保序结果缓冲同时施加 **条数上限 `max_pipeline_depth`** 与 **字节上限 `max_pending_response_bytes`**（彻底防大 Value 队头 OOM）。
- **背压配合**：在 `te::net::TcpServer` 的 `OnConnection` 回调中逐连接设置 `SetHighWaterMarkCallback()` 与 `SetWriteCompleteCallback()` 滞回控制 `StopRead()` / `StartRead()` **并联动暂停后续 Pipeline 派发**（仅 `StopRead()` 无法阻断已在途响应持续写入 `output_buffer_`）。
- **`AUTH` 与事务语义**：`AuthGuard` 置于共享 `SessionHandler` 层（同时覆盖 `legacy_net` 与 `te::net`）；在 `MULTI` 队列内拒绝 `AUTH` 返回错误；使用常量时间字节比较防时序侧信道。

---

## 5. 管理面只读端点与 `KVQL` 子集

| 路径 | 方法 | 数据来源（全部非阻塞快照） |
| :--- | :--- | :--- |
| `/api/v1/cluster` | `GET` | `KvBackendClient::GetStoreSnapshots()`（含 `CircuitBreaker` 状态与计数） |
| `/api/v1/regions` | `GET` | `RegionCache::GetRegionSnapshots(offset, limit)`（内部短共享锁拷贝快照） |
| `/api/v1/locks` | `GET` | `LockResolver::GetStatsSnapshot()`（原子计数器：冲突/解析/回滚） |
| `/api/v1/tso` | `GET` | `TsoClient::GetCachedTsoSnapshot()`（原子缓存最近 TSO 与延迟，**无 `?refresh=1` 同步 RPC**） |

`KVQL` 只读查询明确读取**原始 KV 视图**（并显式提示与 `W_/L_/D_` MVCC 前缀隔离）：`GET '<key>'`、`SCAN '<prefix>' LIMIT <n>`、`SELECT key, value FROM kv WHERE key BETWEEN '<start>' AND '<end>' [LIMIT <n>]`（复用新增 `ScatterGather::ExecuteScanEntries`）。

---

## 6. 性能基准（严格单变量对照）

1. **`RAFTPROXY_USE_TE_CORO` 复测**：核实 Batch 16 收尾已将 `te_rpc_awaiter.h` 收敛至单 `std::make_shared<RpcCallState>`（16B SBO），顺带拆分同线程 vs 跨线程（`std::make_shared<Completion>`）开销归因。
2. **`legacy_net` vs `te::net` 单变量对照**：先固定串行 Pipeline 对比纯网络层切换，再单独叠加顺序屏障并发 Pipeline，避免多变量混杂。
