# 轻量级 Reactor 网络库（net）技术设计文档

## 1. 项目概述与设计目标

本项目旨在参考 [muduo](https://github.com/chenshuo/muduo) 的 One Loop Per Thread + Reactor 架构，使用现代 C++（**C++17 核心，兼容 C++20 编译与链接，零 Boost 依赖**）构建一个与上层业务完全解耦的通用网络基础库（下文简称 **`net`**，命名空间 `te::net`）。

> **与仓库既有代码的边界说明**：`raft_storage/RaftKV/include/raftkv/net/` 已有部分轻量 Reactor 实现，`common/telemetry` 已有 `metrics_http_server.cc`。`common/net/` 作为完全独立、零业务依赖的通用网络库从零设计，后续按需替换或统一。

### 1.1 核心设计目标

- **零 Boost / 零业务耦合**：完全基于标准库与 POSIX/Linux 系统调用实现；对外接口**绝不引用** `trading_common`、`MatchEngine`、`OmsLedger`、`RaftKV`、`RaftPD`、`RaftProxy` 等任何业务类型或协议。
- **C++17/C++20 双向兼容**：CMake 使用 `target_compile_features(te_net PUBLIC cxx_std_17)`（不强制覆写 `CMAKE_CXX_STANDARD`），`-Werror` 仅设为 `PRIVATE`；头文件避免使用仅限 C++20 的语法，同时禁用在 C++20 中已移除的 API（如 `std::shared_ptr::unique()`），确保 `RaftKV`/`RaftPD`（C++17）与 `trade_engine/*`/`RaftProxy`（C++20）均可直接链接。
- **修复原版 `muduo` 的已知并发/C++20 缺陷**：
  - `EventLoop::quit_`、`TcpConnection::state_` 统一使用 `std::atomic`（消除跨线程 TSan 数据竞争）。
  - `TcpConnection` / `Connector` 跨线程投递与异步回调统一捕获 `shared_from_this()` / `weak_ptr`（消除原版裸 `this` 的 UAF 风险）。
  - `TcpClient` 析构移除 C++20 已删除的 `shared_ptr::unique()`，且 `Connector` 显式持有并取消 `retry_timer_id_`。
  - `SocketsOps` 严格按 `addr->sa_family == AF_INET6 ? sizeof(sockaddr_in6) : sizeof(sockaddr_in)` 传递地址长度（避免 ASan 越界读）；`InetAddress::Resolve` 使用 POSIX `getaddrinfo`/`freeaddrinfo`（替代 `gethostbyname_r`）。
- **可插拔的 I/O 多路复用后端**：抽象 `Poller` 接口，先实现 `EPollPoller`（LT 模式）与 `PollPoller`（`poll(2)` 备选后端），为后续扩展 `io_uring` 预留边界。

### 1.2 核心技术选型总览

| 架构层次 | 核心技术方案 | 关键设计考量 |
| :--- | :--- | :--- |
| 开发语言与构建 | C++17（兼容 C++20）+ CMake + 无框架独立测试可执行文件 | 零 Boost；`PRIVATE` `-Wall -Wextra -Wpedantic -Werror`；ASan/TSan（含 `setarch x86_64 -R`） |
| 基础工具层 | `NonCopyable`、`Timestamp`、`Thread`、`CountDownLatch`、`ThreadPool`、`BlockingQueue`、`WeakCallback`、`Singleton`、`ThreadLocal` | 替换 muduo 对 `boost::any`、`boost::operators`、`boost::circular_buffer` 的依赖（零 Boost） |
| 异步日志层 | `FileUtil` + `LogFile`（按大小/按天滚动）+ 双缓冲 `AsyncLogging` | `stop()` 加锁唤醒并**排空剩余缓冲**；`LogFile` 支持同秒多次滚动后缀；直接用 `::gethostname`/`::getpid` |
| 事件驱动层 | `Channel` + `Poller`（`EPollPoller` + `PollPoller`）+ `EventLoop`（含 `IgnoreSigPipe`） | `eventfd` 跨线程 `Wakeup()`；`timerfd(CLOCK_MONOTONIC)` + 单调时钟驱动 `TimerQueue`；提供 `LoopOnce(timeout_ms)` 支持混合轮询 |
| 并发线程模型 | Main Reactor（`Acceptor`）+ Sub Reactors（`EventLoopThreadPool`）+ 通用 `ThreadPool` | One Loop Per Thread + `SetThreadInitCallback` 支持绑核；跨线程操作严格串行化 |
| 传输与缓冲层 | `Buffer`（`kCheapPrepend` + `readv` + 字节序整数读写）+ `TcpConnection` + `UdpSocket`（组播） | 零业务语义的字节流/数据报接口；`std::any` 上下文；`LocalAddress()` 查询 `port==0` 实际绑定端口 |
| 可选应用协议层 | `codec/LengthHeaderCodec`、`http/`（`HttpContext`/`HttpRequest`/`HttpResponse`/`HttpServer`） | 仅处理通用 HTTP/字节帧（**含 `Content-Length` 请求体解析**）；不包含 Protobuf/RPC |

---

## 2. 整体分层架构与线程模型

### 2.1 分层架构图

```text
+-------------------------------------------------------------------+
| 调用方应用层（完全在 common/net 之外）                                |
| - 通过 std::function 回调与 std::any 上下文接入自定义协议/状态机       |
+-------------------------------------------------------------------+
                |  ConnectionCallback / MessageCallback / WriteCompleteCallback
                v
+-------------------------------------------------------------------+
| [Layer 3] 高层 TCP / UDP / HTTP 抽象层                              |
| - TcpServer (Main EventLoop + Acceptor + EventLoopThreadPool)     |
| - TcpClient (Connector 退避重连 + retry_timer_id_ + TcpConnection) |
| - TcpConnection (Buffer 输入输出、StartRead/StopRead、Half-Close)   |
| - UdpSocket (SOCK_DGRAM 非阻塞收发 + 组播选项 + LocalAddress)        |
| - HttpServer (可选，GET/POST + Content-Length + Keep-Alive)        |
+-------------------------------------------------------------------+
                |  Channel 事件注册 / 定时任务
                v
+-------------------------------------------------------------------+
| [Layer 2] Reactor 事件循环层                                        |
| - EventLoop (atomic quit_、pending_functors_、eventfd、LoopOnce)   |
| - TimerQueue (timerfd CLOCK_MONOTONIC + 单调时钟有序集合)            |
| - Poller 接口 -> EPollPoller / PollPoller                          |
| - Channel (fd + interested/revents + weak_ptr tie)                |
+-------------------------------------------------------------------+
                |  fd 操作与缓冲管理
                v
+-------------------------------------------------------------------+
| [Layer 1] 基础工具与 Socket 封装层                                   |
| - Buffer / InetAddress (含 getaddrinfo Resolve) / Socket / Endian  |
| - SocketsOps (非致命 bool + error 返回，正确 sockaddr 长度)          |
| - Timestamp / CurrentThread / Thread / CountDownLatch / ThreadPool|
| - BlockingQueue / WeakCallback / Singleton / ThreadLocal          |
| - Logging / LogStream / FileUtil / LogFile / AsyncLogging         |
+-------------------------------------------------------------------+
```

### 2.2 线程模型与跨线程安全不变量

| 角色 | 数量 | 核心职责 | 线程安全不变量 |
| :--- | :--- | :--- | :--- |
| Main Reactor 线程 | 1 | 托管 `Acceptor` 监听 fd，非阻塞 `accept4` 后轮询派发给 Sub Reactor | 每个 `EventLoop` 与创建线程严格一一绑定；退出前受互斥/生命周期保护 |
| Sub Reactor 线程 | N（可为 0，退化为单线程） | 托管已建立连接的 `TcpConnection`，执行非阻塞读写与业务回调 | `state_` 为 `std::atomic`；所有 `Channel`/fd 读写均在所属 `io_loop` 中执行 |
| 通用 `ThreadPool`（可选） | M | 承接阻塞或纯计算任务，避免阻塞 IO 线程 | 任务队列互斥保护；`Stop()` 排空并安全 join |
| 异步日志线程（可选） | 1 | 定时或满缓冲时将前端日志块批量写入 `LogFile` | 前端持短锁拷贝；`Stop()` 持锁通知并在退出前**完整排空**剩余缓冲 |

---

## 3. 对外暴露接口与解耦边界

### 3.1 禁止事项（严格解耦原则）

- **禁止**在 `common/net/` 任何头文件或源文件中 `#include` `trading_common`、`common/coro`、`common/tcmalloc_lite`、`raft_storage/*` 或 `trade_engine/*`。
- **禁止**在 `TcpServer` / `TcpClient` / `TcpConnection` / `UdpSocket` API 中出现订单、行情、Raft、Protobuf 或具体业务帧结构。
- 业务协议编解码器（如 `LengthHeaderCodec`）只能处理纯字节流（`Buffer` + `std::string_view`），不包含任何领域字段。

### 3.2 最小核心 API 轮廓（`namespace te::net`）

```cpp
// 核心回调类型（仅暴露 Buffer 与 TcpConnectionPtr）
using TcpConnectionPtr = std::shared_ptr<TcpConnection>;
using ConnectionCallback = std::function<void(const TcpConnectionPtr&)>;
using CloseCallback = std::function<void(const TcpConnectionPtr&)>;
using WriteCompleteCallback = std::function<void(const TcpConnectionPtr&)>;
using HighWaterMarkCallback = std::function<void(const TcpConnectionPtr&, size_t)>;
using MessageCallback = std::function<void(const TcpConnectionPtr&, Buffer*, Timestamp)>;
using ThreadInitCallback = std::function<void(EventLoop*)>;
using TimerCallback = std::function<void()>;

// 调用方挂载自定义上下文（类型擦除，零耦合）
void SetContext(std::any context);
const std::any& GetContext() const;
std::any* GetMutableContext();

// 非致命错误处理：Acceptor/TcpServer/UdpSocket 提供 Start/Bind 返回 bool + error，
// 并提供 LocalAddress()（通过 getsockname 支持 port == 0 临时端口发现）。
```

### 3.3 后续与 TradeEngine 的组装方向（库本身不感知）

1. **替换 `trade_engine/gateway` 裸 epoll**：使用 `te::net::EventLoop`（配合 `LoopOnce(timeout_ms)` 支持 `md_gateway.cc` 的“无锁环缓冲轮询 + epoll 等待”混合模式）+ `TcpServer`（`SetTcpNoDelay(true)` + `SetThreadInitCallback` 绑核 + `LocalAddress()`）+ `UdpSocket`（组播 `IP_MULTICAST_LOOP`/`TTL`/`IF` + `MSG_DONTWAIT | MSG_NOSIGNAL`）替代 `md_gateway.cc` / `order_gateway.cc` 的手写 `epoll_create1`/`epoll_wait`/`eventfd`。
2. **与 `common/coro` 联动（可选）**：在调用方编写薄 Awaiter 与 `EventLoopExecutor`，将 `EventLoop::QueueInLoop` / `TcpConnection` 异步回调桥接为 `co_await`。
3. **与 `common/tcmalloc_lite` 联动（可选）**：通过自定义 `Buffer` 底层分配策略做性能对比基准测试。
4. **范围取舍说明（与完整 `muduo` 对比）**：明确**不内置** `muduo/net/protobuf/`、`muduo/net/protorpc/`（避免引入 Protobuf 依赖）；`muduo/net/inspect/` 由 `common/telemetry` 覆盖；`ZlibStream`/`GzipFile`/`Date`/`TimeZone`/`ProcessInfo`/`Exception` 作为按需扩展预留。

---

## 4. 关键数据结构与防坑设计细节

- **`Buffer`**：内部为 `std::vector<char>`，`reader_index_` / `writer_index_` 划分 `prependable`（默认 `kCheapPrepend = 8`）、`readable`、`writable` 三段；提供 `PeekInt{16,32,64}` / `ReadInt{16,32,64}` / `AppendInt{16,32,64}` / `PrependInt{16,32,64}` 网络字节序工具；读取 fd 时使用 `readv` + 64KB 栈上临时缓冲区。
- **`TcpConnection::Send(Buffer*)` 零拷贝语义**：跨线程 `Send(Buffer*)` 不可直接与 `output_buffer_` swap（数据竞争），且 C++17 `std::function` 要求可拷贝 callable（按值捕获 `Buffer` 仍会拷贝）。方案：使用 `std::shared_ptr<Buffer>` 封装转移后的 `Buffer` 投递到 `QueueInLoop`（或在 `pending_functors_` 使用 move-only 任务包装）。
- **`Channel::Tie`**：`TcpConnection::ConnectEstablished()` 时调用 `channel_->Tie(shared_from_this())`；`Channel::HandleEvent()` 在分发前 `tie_.lock()` 延长连接对象生命期，防止回调内移除连接导致 UAF。
- **`EventLoop` 唤醒与安全退出**：`quit_` 为 `std::atomic<bool>`；`RunInLoop(cb)` 在本线程直接执行，跨线程加锁压入 `pending_functors_`；析构与 `EventLoopThread::~EventLoopThread()` 通过互斥/条件同步确保 `Loop()` 完全退出且不再有外部线程调用 `Wakeup()` 后才关闭 `wakeup_fd_`。
- **`TimerQueue` 单调时钟域**：**禁止混用 wall-clock 与 monotonic 时钟**。`TimerQueue` 内部排序与 `timerfd_create(CLOCK_MONOTONIC, ...)` 统一使用单调时钟（`std::chrono::steady_clock`）；wall-clock `Timestamp` 仅用于日志与显式 `RunAtWallTime`（如需）。内部使用 `unique_ptr<Timer>`、`active_timers_`、`canceling_timers_` 与 `calling_expired_timers_` 标志，防止 Loop 退出前泄漏与回调内自取消竞态。
- **`EPollPoller` vs `PollPoller` 索引语义隔离**：`kNew`/`kAdded`/`kDeleted` 三态仅属于 `EPollPoller` 内部；`PollPoller` 的 `channel->index()` 存储 `pollfds_` 下标（`-1` 表示未加入），且 `RemoveChannel()` 必须重置 `channel->SetIndex(-1)` 以支持移除后重新添加。
- **`AsyncLogging` 完整排空与可配置过载阈值**：`Stop()` 必须在持锁下置位 `running_ = false` 并 `notify_one()`，后台线程退出循环后必须**再执行一次最终 drain/flush** 确保停机不丢日志；过载丢弃阈值设为可配置（单测全量无丢失压测时可显式关闭丢弃或放大阈值）。

---

## 5. 目录结构规范

```text
common/net/
├── CMakeLists.txt
├── net_technical_design.md
├── net_feature_record.md
├── include/te/net/
│   ├── base/
│   │   ├── noncopyable.h
│   │   ├── copyable.h
│   │   ├── timestamp.h
│   │   ├── current_thread.h
│   │   ├── thread.h
│   │   ├── countdown_latch.h
│   │   ├── weak_callback.h
│   │   ├── singleton.h
│   │   ├── thread_local.h
│   │   ├── thread_local_singleton.h
│   │   ├── blocking_queue.h
│   │   ├── bounded_blocking_queue.h
│   │   ├── thread_pool.h
│   │   ├── log_stream.h
│   │   ├── logging.h
│   │   ├── file_util.h
│   │   ├── log_file.h
│   │   └── async_logging.h
│   ├── buffer.h
│   ├── endian.h
│   ├── inet_address.h
│   ├── sockets_ops.h
│   ├── socket.h
│   ├── udp_socket.h
│   ├── callbacks.h
│   ├── channel.h
│   ├── poller.h
│   ├── epoll_poller.h
│   ├── poll_poller.h
│   ├── timer_id.h
│   ├── timer.h
│   ├── timer_queue.h
│   ├── event_loop.h
│   ├── event_loop_thread.h
│   ├── event_loop_thread_pool.h
│   ├── acceptor.h
│   ├── connector.h
│   ├── tcp_connection.h
│   ├── tcp_server.h
│   ├── tcp_client.h
│   ├── codec/
│   │   └── length_header_codec.h
│   └── http/
│       ├── http_request.h
│       ├── http_response.h
│       ├── http_context.h
│       └── http_server.h
├── src/
│   ├── base/
│   ├── http/
│   └── ...
└── tests/
    ├── base/
    ├── net/
    └── bench/
```
