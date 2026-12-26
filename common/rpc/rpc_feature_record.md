# 协程化异步 RPC 框架（rpc）逐特性开发与验收清单（Rev 2）

本清单将 `common/rpc/` 拆分为 **5 个阶段（Phase 0–4）、18 个细粒度 Feature**，基于 **C++20** 与既有 **`common/net`（Batch 13）+ `common/coro`（Batch 14）**，严格遵守 **零 Boost、零业务耦合、零改动既有模块** 约束。

> **状态说明**：已完成首轮 `Gemini Helium (High)` 审查并按全部 P0/P1/P2 意见重构；Phase 0（`F0.1`、`F0.2`）已完成并通过审查与 Debug/ASan+UBSan/TSan/Release 四配置验收，Phase 1–4 待开发（`[ ]`）。

---

## Phase 0：工程脚手架与协议契约

### [x] F0.1 初始化 `common/rpc` CMake 工程

- **目标**：搭建 `te_rpc`（`STATIC`，alias `te::rpc`），`target_compile_features(... PUBLIC cxx_std_20)`，单向链接 `te::net` 与 `te::coro`；配置 ASan/UBSan/TSan（`setarch x86_64 -R`）预设。
- **文件位置**：`common/rpc/CMakeLists.txt`、`include/te/rpc/`、`src/`、`tests/`
- **核心约束**：不依赖 Boost、`common/sbe`、`common/io_uring` 或任何业务模块；不修改 `common/net`、`common/coro`。
- **测试验收**：独立构建通过 `smoke_test`。

### [x] F0.2 冻结 24B 协议帧头、`flags` 位域与状态码

- **目标**：冻结 `RpcFrameHeader`（magic `0x5250`、version `1`、`flags` 四位定义、`status`、`req_id`、`method_id`、`crc32c` 置零覆盖 `header || payload`）与 `RpcStatus`（含 `kLoopStopped`）/`CallOptions`。
- **文件位置**：`include/te/rpc/types.h`、`include/te/rpc/protocol.h`
- **测试验收**：`static_assert` 校验大小 24B 与各字段偏移；`flags` 组合零歧义。

---

## Phase 1：编解码、多路复用通道与竞态安全协程桥接

### [x] F1.1 `RpcCodec`（零多余拷贝分帧 + 独立 CRC32C + 超限 `ForceClose`）

- **目标**：对齐 4B 大端长度前缀格式，热路径采用 `Buffer::PeekInt32()` + `Retrieve()`（避免 `LengthHeaderCodec::TryDecode` 额外 `std::string` 拷贝）；超限长度/错魔数强制回调 `ForceClose()`（非半关闭 `Shutdown()`）；内置独立 CRC32C（有意不依赖 A2）。
- **文件位置**：`include/te/rpc/codec.h`、`src/codec.cc`
- **测试验收**：覆盖粘包、半包、超限包立即断连、比特翻转校验失败与零多余 string 分配。

### [ ] F1.2 `EventLoopExecutor`（含 `LoopAlive` `weak_ptr` 守卫）与 `AsyncSleep`

- **目标**：将 `te::net::EventLoop::QueueInLoop` 适配为 `te::coro::Executor`，内置 **`LoopAlive { std::mutex mu; bool alive; EventLoop* loop; }`** 守卫——`Post()` 持锁判活并调用 `QueueInLoop()` 且包裹 **RAII `DropGuard`**（未执行析构时触发 `kLoopStopped`），停机遵循 **`Invalidate() → 排空 pending_functors_ → Quit()`**；自封装 `AsyncSleep`（取消经 `EventLoopExecutor::Post` 切回原 IO 线程并调用 `loop->Cancel(timer_id)` 清理定时器）。
- **文件位置**：`include/te/rpc/event_loop_executor.h`、`src/event_loop_executor.cc`
- **测试验收**：跨线程 `SwitchTo` 准确切线程；模拟 Loop 停机后 `Post` 安全失败不挂起不崩溃；`AsyncSleep` 取消零泄漏。

### [ ] F1.3 `PendingCallTable` 单控制块与四方竞态保护

- **目标**：单一 `shared_ptr<CallState>` 控制块满足 `std::function` 16B SBO；`stop_callback` 置于 **Awaiter 侧**无锁 `reset()`（防 AB-BA 死锁）；跨线程完成前**拷贝 `cb`** 再 `Post`（失败 `SetException` 防永久挂起）；`EventLoop::RunAfter` 定时器仅持 `weak_ptr`。
- **文件位置**：`src/pending_call_table.h`、`src/pending_call_table.cc`
- **测试验收**：回包/超时/取消/断线/Loop 退出并发注入，断言严格恰好完成一次、零双 resume、零死锁、TSan 零告警。

### [ ] F1.4 `RpcChannel` 全双工连接（默认 `TCP_NODELAY` + 心跳前置分流）

- **目标**：封装 `te::net::TcpConnection` 多路复用收发，建连默认 `SetTcpNoDelay(true)`；识别 `flags & kIsHeartbeat` 前置应答分流（不入 `PendingCallTable`）；断线时批量清理全部在途请求返回 `kConnectionClosed`。
- **文件位置**：`include/te/rpc/rpc_channel.h`、`src/rpc_channel.cc`
- **测试验收**：单连接 1,000 乱序并发回包精确路由；断线瞬间在途请求全部快速失败。

---

## Phase 2：服务端运行时与可靠性治理

### [ ] F2.1 `RpcServer` 不可变 `MethodRegistry` 与协程分发

- **目标**：`Start()` 前完成注册、启动后只读不可变（多 IO 线程零锁访问）；非致命 `Start()`；未知方法返回 `kMethodNotFound`；handler 最外层 `catch (...)` 记录日志并返回 `kInternalError`（绝不逃逸进 `AsyncScope`）。
- **文件位置**：`include/te/rpc/rpc_server.h`、`src/rpc_server.cc`
- **测试验收**：多 IO 线程并发调用正常与抛异常 handler，服务稳态不崩溃。

### [ ] F2.2 `EventLoop` ↔ `ThreadPoolExecutor` 业务卸载

- **目标**：慢 handler 自动 `SwitchTo(worker_pool)`，完成后经 `EventLoopExecutor`（含 `LoopAlive` 保护）安全切回原连接 IO 线程发回包。
- **文件位置**：`src/rpc_server.cc`
- **测试验收**：50ms 阻塞慢 RPC 不阻塞同 IO 线程快 RPC（保持亚毫秒）。

### [ ] F2.3 基于 `AsyncScope` 的幂等优雅停机（保持 `TcpServer` 存活至排空）

- **目标**：停机严格按三步：① 原子 `admit_state_` 置 **`kStoppingBit`** 拒新连接（`ForceClose`）与新请求（`kOverloaded`），**并等待所有在途 `Spawn()` 准入临界区退出**（彻底消除 `stopping_` 与 `AsyncScope::Spawn()` TOCTOU）→ ② **保持 `TcpServer` 存活**并由单协程门控幂等调用 `co_await scope_.Join()` 排空在途 handler → ③ 排空后在 `loop_` 线程销毁 `TcpServer` 与定时器。
- **文件位置**：`src/rpc_server.cc`
- **测试验收**：500 在途慢请求 + 并发两次调用 `StopAndDrain()` + 注入 handler 异常，断言零中断、零崩溃、ASan 零帧泄漏。

### [ ] F2.4 心跳探活、空闲回收与 TCP 级背压滞回

- **目标**：通过 `EventLoop::RunEvery`/`RunAfter` 实现心跳与空闲回收；超出 `max_inflight` 或 `output_buffer_` 高水位时联动 `TcpConnection::StopRead()` / `StartRead()` 与 `SetWriteCompleteCallback()` 做滞回背压。
- **文件位置**：`src/rpc_server.cc`、`src/rpc_channel.cc`
- **测试验收**：假死对端被超时踢出；慢消费与突发流量触发 `StopRead`/`StartRead` 滞回且内存有界。

---

## Phase 3：客户端连接池与集群容错

### [ ] F3.1 `RpcClient` 单点管理（复用 `TcpClient::EnableRetry()`）

- **目标**：基于 `te::net::TcpClient::EnableRetry()` 实现懒建连与自动重连（明确文档记录退避参数由内部 `Connector` 管控），停机安全取消在途连接尝试。
- **文件位置**：`include/te/rpc/rpc_client.h`、`src/rpc_client.cc`
- **测试验收**：服务端重启后客户端自动重连并恢复正常 RPC 调用。

### [ ] F3.2 `ConnectionPool` 线程模型与健康检查

- **目标**：显式规定每个后端 Endpoint 池归属单个 `EventLoop`（或每 IO 线程分片独立池），避免跨线程竞争；周期健康探活与自动摘除/恢复。
- **文件位置**：`include/te/rpc/connection_pool.h`、`src/connection_pool.cc`
- **测试验收**：3 节点池故障 1 台无缝切换剩余 2 台，恢复后自动纳回轮转；TSan 零告警。

### [ ] F3.3 新 `req_id` 幂等重试、`AsyncSleep` 退避与超时预算传播

- **目标**：每次重试**重新分配新 `req_id`**（防旧尝试迟到回包污染新尝试）；使用 `AsyncSleep` 做非阻塞退避；每轮扣减已耗时间，预算不足立即返回 `kTimeout`；非幂等请求绝不自动重试。
- **文件位置**：`include/te/rpc/retry_policy.h`、`src/retry_policy.cc`
- **测试验收**：人为让第 1 次请求迟到返回不同载荷，验证第 2 次重试精准丢弃迟到包且预算受控。

### [ ] F3.4 `CircuitBreaker`（单探测 `HalfOpen`）与负载均衡

- **目标**：`HalfOpen` 仅放行 `1` 个并发探测；语义错误（`kBadRequest`/`kMethodNotFound`/`kCancelled`）不计入失败率；提供 `RoundRobin` / `LeastInflight` 策略。
- **文件位置**：`include/te/rpc/circuit_breaker.h`、`include/te/rpc/load_balancer.h`
- **测试验收**：并发 20 请求击中 `HalfOpen` 熔断器仅 1 个放行其余返回 `kCircuitOpen`；大量 `kMethodNotFound` 不误触发熔断。

---

## Phase 4：竞态压测、性能基准与验收

### [ ] F4.1 五方竞态（回包/超时/取消/断线/Loop 退出）压力测试

- **目标**：4 线程随机注入 100,000 次在途 RPC 与五方竞争事件。
- **文件位置**：`common/rpc/tests/race_stress_test.cc`
- **测试验收**：TSan + ASan 零告警、零挂起、零泄漏。

### [ ] F4.2 多节点故障转移与背压集成测试

- **目标**：3 节点模拟宕机、慢阻塞与 10× 突发流量，验证熔断、均衡与 TCP 滞回背压协同。
- **文件位置**：`common/rpc/tests/cluster_fault_test.cc`
- **测试验收**：健康节点成功率与 P99 稳定，故障节点恢复无残留连接。

### [ ] F4.3 `te::rpc` 吞吐与尾延迟基准测试

- **目标**：Release `-O3` 测 1/4 线程、`c=1/16/64`、256B/4KB QPS 与 P50/P99/P99.9 RTT；与 `RaftKV` 基线参考对比时明确标注 Protobuf/IEEE CRC32 与裸载荷差异。
- **文件位置**：`common/rpc/tests/bench/rpc_bench.cc`
- **测试验收**：输出完整基准表且无 40ms delayed-ACK 尾延迟。

### [ ] F4.4 独立外部工程零业务依赖验收

- **目标**：验证仅依赖 `te::net` 与 `te::coro`，Debug/ASan+UBSan/TSan/Release 全配置通过。
- **文件位置**：`common/rpc/tests/`
- **测试验收**：零编译警告、全部测试通过。
