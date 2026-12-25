# 协程化异步 RPC 框架（rpc）技术设计文档（Rev 2）

## 1. 项目概述与设计目标

本项目旨在基于仓库**已落地**的 `common/net`（`te::net`，Batch 13）与 `common/coro`（`te::coro`，Batch 14），构建一个轻量级、通用、零 Boost、零业务耦合的 **C++20 协程化异步 RPC 框架**（目录 `common/rpc/`，命名空间 `te::rpc`，CMake target `te::rpc`）。

> **与既有代码的边界说明**：**不修改** `common/net`、`common/coro` 或 `RaftKV` 既有代码，也不依赖尚未开发的 `common/sbe`。CRC32C 在本模块内有意保持独立内联实现以维持零跨 Batch 耦合。

### 1.1 C++ 标准与构建兼容性决策

- `target_compile_features(te_rpc PUBLIC cxx_std_20)`，单向链接 `te::net` 与 `te::coro`。
- `-Wall -Wextra -Wpedantic -Werror` 仅设于 `PRIVATE`。

---

## 2. 整体分层架构

```text
+-------------------------------------------------------------------+
| 调用方业务服务 / 基准测试                                            |
| - Start() 前完成 MethodRegistry 注册（Start 后只读不可变）           |
| - co_await client.Call(method_id, payload, CallOptions)            |
+-------------------------------------------------------------------+
                |
                v
+-------------------------------------------------------------------+
| [Layer 3] 客户端集群治理（连接池、重试、熔断、负载均衡）             |
| - RpcClient（单点重连，复用 TcpClient::EnableRetry()）               |
| - ConnectionPool（显式绑定 IO EventLoop 与跨线程提交模型）           |
| - RetryPolicy（每次重试分配新 req_id + 异步 Sleep Awaiter + 剩余预算）|
| - CircuitBreaker（HalfOpen 单探测限流 + 忽略客户端语义错误）         |
+-------------------------------------------------------------------+
                |
                v
+-------------------------------------------------------------------+
| [Layer 2] 服务端与会话运行时                                        |
| - RpcServer（原子 stopping_ 拒新 + 保持 TcpServer 存活至 Join 完毕）|
| - EventLoopExecutor（LoopAlive weak 守卫，防 QueueInLoop 退出后吞单）|
| - Optional WorkerPool（EventLoop <-> ThreadPoolExecutor 切换）     |
| - Heartbeat & IdleReaper（基于 EventLoop::RunEvery / RunAfter）    |
+-------------------------------------------------------------------+
                |
                v
+-------------------------------------------------------------------+
| [Layer 1] 协议帧、多路复用通道与竞态安全桥接                         |
| - RpcFrameHeader（24B 大端 + 冻结 flags 位与 CRC32C 覆盖范围）       |
| - RpcCodec（PeekInt32/Retrieve 零多余 string 拷贝 + ErrorCallback 强断）|
| - PendingCallTable（单 shared_ptr 控制块 + Awaiter 侧无锁 stop_cb_）|
| - RpcChannel（建连默认 TCP_NODELAY + 心跳帧前置分流 + TCP 级背压）   |
+-------------------------------------------------------------------+
                |
                v
      [已有] te::net (Batch 13)  +  [已有] te::coro (Batch 14)
```

---

## 3. 冻结协议帧头与核心接口（`namespace te::rpc`）

### 3.1 24B 大端帧头布局

| 偏移 | 长度 | 字段 | 说明 |
|---:|---:|---|---|
| 0 | 2 | `magic` | `0x5250`（`"RP"`） |
| 2 | 1 | `version` | `1` |
| 3 | 1 | `flags` | bit0: `kIsResponse`, bit1: `kIsHeartbeat`, bit2: `kHasCrc32c`, bit3: `kCompressed` |
| 4 | 2 | `status` | `RpcStatus`（请求帧固定为 0） |
| 6 | 2 | `reserved` | 置 0 |
| 8 | 8 | `req_id` | 连接内唯一；**每次重试必须分配新 `req_id`** |
| 16 | 4 | `method_id` | 方法路由 ID |
| 20 | 4 | `crc32c` | **置 0 后覆盖 `header(24B) || payload`**（当 `kHasCrc32c` 置位） |

外层固定为 4B 大端长度前缀（兼容 `LengthHeaderCodec` 分帧格式，但热路径直接走 `Buffer::PeekInt32()` + `Retrieve()` 避免额外 `std::string` 拷贝；超限长度立即 `ForceClose()` 而非仅 `Shutdown()`）。

---

## 4. 关键机制与并发/生命期不变量（针对真实 `common/net` & `common/coro` 契约）

### 4.1 `PendingCallTable` 四方竞态铁律（回包 / 超时 / 取消 / 断线）

1. **防 `std::stop_callback` AB-BA 死锁**：`stop_callback` **禁止**存放在受锁保护的 `PendingCallTable` 条目中；必须放在 Awaiter 侧并对齐 `common/coro/include/te/coro/cancellation.h` 在未持锁状态下执行 `reset()`。
2. **跨线程恢复亲和性与异常安全（吸取 Batch 16 I3.1 B1 教训）**：`te::coro::Callback<T>::SetValue()` 会在**调用线程**同步 resume 协程。因此外部线程取消或异线程回包必须经 `EventLoopExecutor::Post` 切回发起方 IO 线程；且 **`Post` 前必须拷贝 `cb`（严禁 `std::move(cb)`）**，确保若 `Post` 抛异常 `catch (...)` 中 `cb.SetException(...)` 依然有效，杜绝协程永久挂起。
3. **防 `EventLoop::QueueInLoop` 退出后静默吞单 / check-then-act UAF**：已核对 `common/net/src/event_loop.cc`，`QueueInLoop` 在 Loop 停止后不报错也不排空 `pending_functors_`。因此 `LoopAlive` 定义为 **`struct LoopAlive { std::mutex mu; bool alive{true}; te::net::EventLoop* loop{nullptr}; };`**（由 `EventLoopExecutor` 以 `std::shared_ptr`/`std::weak_ptr` 持有，回调绝不裸持 `EventLoop*`）。`Post()` **必须在 `std::lock_guard<std::mutex> lock(state->mu)` 内判活并持锁调用 `state->loop->QueueInLoop(...)`**（锁序固定为 `LoopAlive::mu -> EventLoop::mutex_`，彻底消除 check-then-act TOCTOU UAF），且投递回调必须包裹 **RAII `DropGuard`**（析构时若未执行则触发 `SetException(kLoopStopped)`）。停机顺序强制为：**先 `Invalidate()`（持锁置 `alive = false; loop = nullptr;`）→ 在 Loop 线程排空剩余 `pending_functors_` → 再 `Quit()`**，杜绝 `Loop()` 先退出导致回调滞留静默销毁而协程永久挂起。
4. **单控制块 16B SBO**：将 `{loop_alive, cb, completed, req_id}` 封装进单个 `std::make_shared<CallState>()`，确保 `std::function` 仅捕获一个轻量 `shared_ptr`（≤ 16B），避免额外堆分配。

### 4.2 `RpcServer::StopAndDrain()` 真实停机顺序（契合 `TcpServer`）

经核对 `common/net/include/te/net/tcp_server.h`，**`te::net::TcpServer` 没有 `Stop()` 方法**，且 `~TcpServer()` 会立即销毁所有连接与 `EventLoopThreadPool`；同时 `te::coro::AsyncScope` 无内置关闭状态，`Join()` 见 `active_ == 0` 立即返回且 `~AsyncScope()` 强断言 `ActiveCount() == 0`。因此正确幂等停机顺序为：
1. **原子准入门控（防 `stopping_` 与 `Spawn()` TOCTOU）**：使用带最高位 `kStoppingBit` 的原子计数 `admit_state_` 包裹 `OnConnection`/`OnMessage` 准入段——置 `kStoppingBit`（新连接立即 `ForceClose()`、新请求回 `kOverloaded`），**并等待所有正在执行 `scope_.Spawn()` 的 worker IO 线程退出准入临界区（低位计数归零）**，严禁在 worker 仍处于 `if (!stopping_)` 与 `scope_.Spawn()` 之间时提前 `Join()`；
2. **保持 `TcpServer` 与 `EventLoopThreadPool` 存活**，调用 `co_await scope_.Join()` 排空全部在途 handler（`AsyncScope::Join()` 仅允许**单个协程**等待，须加幂等互斥门控；每个托管 Task 最外层必须 `catch (...)` 记录日志并转回 `kInternalError`，防止首个异常中断 `Join()`）；
3. 排空完毕后，在所属 `loop_` 线程内安全销毁 `TcpServer` 与所有定时器；`MethodRegistry` 在 `Start()` 后严格只读不可变。

### 4.3 心跳、背压与重试治理

- **建连默认 `TCP_NODELAY`**：`RpcChannel` 建立后立即 `conn->SetTcpNoDelay(true)`，杜绝 40ms delayed-ACK 尾延迟。
- **心跳前置分流**：解码器识别 `flags & kIsHeartbeat` 后直接响应 Pong/刷新活跃时间，**不进入** `PendingCallTable` 或业务线程池。
- **TCP 级背压**：超出单连接/全局 `max_inflight` 时，结合 `TcpConnection::StopRead()` / `StartRead()` 与 `SetHighWaterMarkCallback()` / `SetWriteCompleteCallback()` 滞回暂停读入，避免持续回写 `kOverloaded` 打爆 `output_buffer_`。
- **重试与退避**：`AsyncSleep` **禁止**直接依赖会在外部取消线程同步 resume 且漏撤定时器的 `FromCancellableCallback` 裸语义；必须自封装 `TimerSleepAwaiter`：提前取消时经 `EventLoopExecutor::Post` **切回原 `EventLoop` 线程恢复协程**并通过 RAII guard 调用 `loop->Cancel(timer_id)` 清理定时器。每次重试重新计算剩余超时预算并**分配新 `req_id`**（防止上一次尝试的迟到回包污染本次结果）。
- **熔断器语义分类**：`HalfOpen` 状态最多放行 `1` 个探测请求；客户端语义错误（`kBadRequest`/`kMethodNotFound`/`kCancelled`）**不计入**失败率触发熔断。
- **定时器接口**：统一通过 `te::net::EventLoop::RunAfter` / `RunEvery` / `Cancel`（`TimerQueue` 为 `EventLoop` 私有成员）。

---

## 5. 性能基准与验证策略

- **单元测试**：覆盖 24B 帧头/CRC/超限 `ForceClose`、单连接万级并发多路复用、四方竞态（回包/超时/取消/断线 + `Loop` 退出）、`StopAndDrain` 幂等与异常隔离、心跳分流、TCP 背压滞回、新 `req_id` 重试、`HalfOpen` 单探测熔断。
- **基准测试**：Release `-O3` 测量 1/4 IO 线程、`c=1/16/64`、256B/4KB 载荷 QPS 与 P50/P99/P99.9 RTT（与 `RaftKV` 对比时注明 Protobuf/IEEE CRC32 与裸载荷/CRC32C 差异，补充对齐载荷对照）。
