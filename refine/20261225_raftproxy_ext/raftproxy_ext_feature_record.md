# RaftProxy 协议增强、管理面与 `te::net` 接入（raftproxy_ext）逐特性开发与验收清单（Rev 2）

本清单将 `refine/20261225_raftproxy_ext` 拆分为 **5 个阶段（Phase 0–4）、18 个细粒度 Feature**，严格限定在既有 **`raft_storage/RaftProxy`（C++20）** 内部演进（复用已落地的 `common/net` 与 `common/coro`），遵守 **零改动 `RaftKV`/`RaftPD`/`common/*`、默认 `OFF` 开关安全接入** 约束。

> **状态说明**：已完成首轮 `Gemini Helium (High)` 审查并按全部 P0/P1/P2 意见重构；**Phase 0（F0.1–F0.3）、Phase 1（F1.1–F1.5）、Phase 2（F2.1–F2.4）、Phase 3（F3.1–F3.3）与 Phase 4（F4.1–F4.3）全部已完成并通过 `Gemini Helium (High)` 审查合入**。

---

## Phase 0：解耦分帧、可选开关与管理面骨架

### [x] F0.1 `RespParser` 解耦 `raftkv::Buffer` 与收紧默认限制

- **目标**：新增接受 `std::string_view` + 返回已消费字节数的零拷贝解析核心（保留 `raftkv::Buffer*` 兼容重载），避免前端在 `te::net::Buffer` 与 `raftkv::Buffer` 间双倍拷贝；将默认 `max_bulk_string_bytes` 从 `512 MB` 收紧至可配置安全值（如 `16 MiB`）。
- **文件位置**：`raft_storage/RaftProxy/include/raftproxy/protocol/resp_parser.h`、`src/protocol/resp_parser.cc`
- **测试验收**：零拷贝 `string_view` 与 `raftkv::Buffer` 两种入口解析一致性 100%，超大 Bulk 声明立即报错拒断。

### [x] F0.2 `RAFTPROXY_USE_TE_NET` 开关、Sanitizer 传播与双 Loop 桥接

- **目标**：在 `RaftProxy/CMakeLists.txt` 新增默认 `OFF` 开关（仿照 `te::coro` save/restore `TE_NET_ENABLE_{ASAN,TSAN,UBSAN}` 并设 `TE_NET_BUILD_TESTS=OFF`）；实现基于 `weak_ptr<FrontendSession>` + `weak_ptr<LoopAlive>` 的双 Loop 桥接与 **§3.1 四步无 UAF 停机顺序**（`SessionHandler` 全程归属后端 Loop 线程）。
- **文件位置**：`raft_storage/RaftProxy/CMakeLists.txt`、`include/raftproxy/server/te_net_proxy_server.h`、`src/server/te_net_proxy_server.cc`
- **核心约束**：不改动 `RaftKV`/`RaftPD`/`common/net` 源码。
- **测试验收**：`(OFF)` 零行为变化；`(ON)` 构建通过高频骤断与停机排空测试（TSan/ASan 零告警）。

### [x] F0.3 HTTP/JSON 管理服务骨架（复用 `te::net::HttpServer`）

- **目标**：新增独立开关 **`RAFTPROXY_ENABLE_ADMIN_HTTP`**（默认 `OFF`；仅 `RAFTPROXY_USE_TE_NET OR RAFTPROXY_ENABLE_ADMIN_HTTP` 时引入 `te::net`）；封装默认绑定 `127.0.0.1` 的 `AdminHttpServer`，内置严格 JSON 字符串转义与路由表；测试验收精确区分 **解析器不支持的方法（`400 Bad Request`，如 `PATCH`/`TRACE`）** 与 **支持但路由禁止的方法（`405 Method Not Allowed`，如对只读路由发 `POST`/`DELETE`）**。
- **文件位置**：`raft_storage/RaftProxy/include/raftproxy/admin/admin_http_server.h`、`src/admin/admin_http_server.cc`
- **测试验收**：覆盖 200 JSON、404、405（`POST`）、400（`PATCH`）与停机无残留线程。

---

## Phase 1：RESP 协议扩展、顺序屏障 Pipeline 与安全治理

### [x] F1.1 RESP 诊断命令扩展（`PING` / `INFO` / `CLIENT LIST`）

- **目标**：在 `command_dispatcher.h/.cc` 与 `proxy_server.cc`（活跃会话只读摘要）扩展 `PING [msg]`、`INFO` 与 `CLIENT LIST`（`command_executor.h` 为纯虚接口，无 `.cc`）。
- **文件位置**：`raft_storage/RaftProxy/include/raftproxy/server/command_dispatcher.h`、`src/server/command_dispatcher.cc`、`src/server/proxy_server.cc`
- **测试验收**：参数校验完整，异常输入返回标准 RESP `-ERR`。

### [x] F1.2 新增游标扫描命令 `RSCAN`（保留既有 `SCAN start end limit` 兼容）

- **目标**：**完整保留既有 4 参数 `SCAN <start_key> <end_key> <limit>` 不破坏回归**；另起命令 **`RSCAN cursor [MATCH prefix] [COUNT n]`**（裁剪 `COUNT` 上限）。
- **文件位置**：`raft_storage/RaftProxy/src/server/command_dispatcher.cc`
- **测试验收**：既有 `command_dispatcher_test` 与 `scatter_gather_test` 零破坏；`RSCAN` 游标遍历无遗漏。

### [x] F1.3 顺序屏障并发 `PipelineDispatcher`（含字节上限防队头 OOM）

- **目标**：仅当 **已鉴权、`session->transaction_active() == false` 且命令位于 `{GET, MGET, PING, INFO}` 严格只读白名单** 时才允许并发派发（`(USE_TE_NET=ON, USE_TE_CORO=OFF)` 无 `AsyncScope`，自动回落串行 Drain + 在途计数排空）；其余**全部命令**（写命令、`MULTI`/`BEGIN`/`EXEC`/`COMMIT`/`DISCARD`/`ROLLBACK`/`AUTH` 及未知命令）一律作为顺序屏障等待排空后串行执行；保序槽位受 `max_pipeline_depth` 与 **`max_pending_response_bytes`** 双上限约束。
- **文件位置**：`raft_storage/RaftProxy/src/server/pipeline_dispatcher.h`、`src/server/pipeline_dispatcher.cc`
- **测试验收**：① 只读乱序完成保序回写 `1..5`；② `SET k 1` + `GET k` 严守读己之写；③ `MULTI/SET/EXEC` 与 `AUTH/GET` 零交错；④ 大响应超字节上限不 OOM。

### [x] F1.4 共享层 `AuthGuard`（含 `MULTI` 态规则）

- **目标**：置于共享 `SessionHandler` 层同时覆盖 `legacy_net` 与 `te::net`；常量时间 token 比对，未认证仅允许 `AUTH`/`PING`；在 `MULTI` 队列内拒绝 `AUTH`。
- **文件位置**：`raft_storage/RaftProxy/include/raftproxy/server/auth_guard.h`、`src/server/client_session.cc`
- **测试验收**：未鉴权 `GET`/`SET` 返回 `-NOAUTH`；错密码返回错误；`MULTI` 内 `AUTH` 被拒。

### [x] F1.5 慢查询环形缓冲 `SlowLog` 与防 DoS 限制

- **目标**：定长环形缓冲记录耗时超过 `slowlog_threshold_us` 的命令（提供 `SLOWLOG GET`）；严格限制最大连接数与空闲超时踢出。
- **文件位置**：`raft_storage/RaftProxy/include/raftproxy/server/slow_log.h`、`src/server/te_net_proxy_server.cc`、`src/server/proxy_server.cc`
- **测试验收**：慢请求精确入表并按环形淘汰；突发连接风暴下内存稳定。

---

## Phase 2：核心只读快照导出、管理 API、背压与 `te::coro` 复测

### [x] F2.1 核心模块导出线程安全只读快照与原子计数器

- **目标**：显式补齐缺失接口：`RegionCache::GetRegionSnapshots(offset, limit)`、`KvBackendClient::GetStoreSnapshots()`（暴露 `CircuitBreaker` 状态与计数）、`LockResolver::GetStatsSnapshot()`（原子计数）与 **`TsoClient::GetCachedTsoSnapshot()`**（后台更新原子缓存，无阻塞 RPC）。
- **文件位置**：`include/raftproxy/route/region_cache.h`、`include/raftproxy/route/pd_client.h`、`include/raftproxy/storage_client/kv_backend_client.h`、`include/raftproxy/storage_client/circuit_breaker.h`、`include/raftproxy/txn/lock_resolver.h` 及对应 `.cc`
- **测试验收**：并发读取快照与后台状态更新压测，TSan 零告警。

### [x] F2.2 四个纯只读 HTTP/JSON 管理端点

- **目标**：基于 F2.1 快照实现 `/api/v1/cluster`、`/api/v1/regions`、`/api/v1/locks`、`/api/v1/tso`（**移除 `?refresh=1` 同步 RPC**，严守零阻塞回调）。
- **文件位置**：`raft_storage/RaftProxy/src/admin/admin_endpoints.cc`
- **测试验收**：验证分页边界、熔断状态与锁计数实时反映、JSON 转义合法无阻塞。

### [x] F2.3 `RAFTPROXY_USE_TE_CORO` 优化后复测（拆分同/跨线程归因）

- **目标**：复跑 `coro_migration_bench` 验证 Batch 16 收尾 `te_rpc_awaiter.h` 单控制块 16B SBO 收益，并单独归因跨线程路径 `std::make_shared<Completion>` 开销。
- **文件位置**：`raft_storage/RaftProxy/results/te_coro_recheck_report.md`
- **测试验收**：产出含 `rpc_c1/c16/c64` 与 P50/P99/P99.9 的完整复测报告及默认开关建议。

### [x] F2.4 `OnConnection` 逐连接高水位滞回背压

- **目标**：在 `TcpServer` 的 `OnConnection` 回调逐连接设置 `SetHighWaterMarkCallback()` 与 `SetWriteCompleteCallback()`，联动 `StopRead()` / `StartRead()` **与暂停后续 Pipeline 派发**。
- **文件位置**：`raft_storage/RaftProxy/src/server/te_net_proxy_server.cc`
- **测试验收**：慢读客户端压测下触发背压滞回且 `output_buffer_` 有界不爆内存。

---

## Phase 3：带 `value` 扫描的 `KVQL` 与故障注入

### [x] F3.1 `ScatterGather::ExecuteScanEntries` 与只读 `KVQL` 解析器

- **目标**：为 `ScatterGather` 新增保留 `(key, value)` 的 `ExecuteScanEntries`（明确无 `read_ts` 跨页语义，读原始 KV 命名空间）；实现非递归安全 `KVQL` 解析器（`GET`/`SCAN`/`SELECT key, value FROM kv WHERE key BETWEEN ... LIMIT ...`）。
- **文件位置**：`include/raftproxy/server/scatter_gather.h`、`src/server/scatter_gather.cc`、`include/raftproxy/query/kvql_parser.h`、`src/query/kvql_parser.cc`
- **测试验收**：覆盖引号转义、大小写关键字、非法区间、超长输入拒绝。

### [x] F3.2 `KVQL` 执行器与热点路由刷新压测

- **目标**：对接 `ExecuteScanEntries` 验证跨多 Region 合并有序且完整返回 `(key, value)`，并压测热点 Key 缓存刷新。
- **文件位置**：`raft_storage/RaftProxy/include/raftproxy/query/kvql_executor.h`、`src/query/kvql_executor.cc`、`tests/unit/kvql_and_hotspot_test.cc`
- **测试验收**：多 Region 范围查询结果完整有序无重复无遗漏。

### [x] F3.3 双 Loop 故障注入端到端测试

- **目标**：Mock PD/KV 后端注入宕机、Epoch 过期分裂、锁冲突、前端骤断与服务停机交错。
- **文件位置**：`raft_storage/RaftProxy/tests/unit/te_net_fault_injection_test.cc`
- **测试验收**：TSan + ASan 零告警、零悬挂回调、零挂起协程。

---

## Phase 4：单变量基准对比与全组合回归

### [x] F4.1 单变量基准对比报告（串行 → 并发 Pipeline → `te::coro`）

- **目标**：严格控制单变量对比 `legacy_net` vs `te::net`（均串行基线），再单独对比开启顺序屏障并发 Pipeline 及 `te::coro`。
- **文件位置**：`raft_storage/RaftProxy/results/te_net_proxy_report.md`
- **测试验收**：产出公平口径数据表与默认开关建议。

### [x] F4.2 管理面畸形 HTTP 输入与并发抓取测试

- **目标**：并发压测 4 个只读端点并注入畸形 URL、超大查询参数、不支持方法（400）与禁写方法（405）。
- **文件位置**：`raft_storage/RaftProxy/tests/unit/admin_http_test.cc`
- **测试验收**：无崩溃、无 JSON 注入、不影响主 RESP 流量。

### [x] F4.3 四种开关组合与全 Sanitizer 回归验收

- **目标**：覆盖 `(USE_TE_NET, USE_TE_CORO)` 的 `(OFF,OFF)/(OFF,ON)/(ON,OFF)/(ON,ON)` 四组合及 Debug/ASan+UBSan/TSan。
- **文件位置**：`raft_storage/RaftProxy/tests/`、`raft_storage/RaftProxy/results/phase4_regression_report.md`
- **测试验收**：全部组合零编译警告、全量测试通过。
