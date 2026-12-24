# 轻量级 Reactor 网络库（net）逐特性开发与验收清单

本清单参考 [muduo](https://github.com/chenshuo/muduo) 将 `common/net/` 拆分为 **6 个阶段（Phase 0–5）、25 个细粒度 Feature**，每个 Feature 可独立编码、单测与提交，严格遵守 **C++17 兼容 C++20、零 Boost、零业务耦合** 约束。

---

## Phase 0：工程脚手架与构建规范

### [x] F0.1 初始化 `common/net` CMake 工程与独立测试入口

- **目标**：搭建 `te_net` 静态库（alias `te::net`），使用 `target_compile_features(te_net PUBLIC cxx_std_17)`，仅 `PRIVATE` 开启 `-Wall -Wextra -Wpedantic -Werror`，提供 ASan/TSan 测试支持（TSan 测试命令附加 `setarch x86_64 -R`）。
- **文件位置**：`CMakeLists.txt`、`include/te/net/`、`src/`、`tests/`
- **核心约束**：不依赖 `boost`、`trading_common` 或任何业务模块；根 `CMakeLists.txt` 后续通过可选 `BUILD_NET` 开关接入。
- **测试验收**：独立 `cmake -S common/net -B build/net` 构建并通过 `smoke_test`；同时验证 `-DCMAKE_CXX_STANDARD=20` 消费工程无警告通过。

---

## Phase 1：基础工具库与异步日志（对标 `muduo/base`）

### [x] F1.1 值/对象语义基类与 `Timestamp`

- **目标**：实现 `NonCopyable`、`Copyable`、`Timestamp`（微秒级 `int64_t` Unix wall-clock 时间戳、格式化字符串、比较运算）。
- **文件位置**：`include/te/net/base/noncopyable.h`、`copyable.h`、`timestamp.h`、`src/base/timestamp.cc`
- **测试验收**：单测覆盖构造、比较、`AddTime`、`TimeDifference`、`ToFormattedString`。

### [x] F1.2 `CurrentThread`、`Thread` 与 `CountDownLatch`

- **目标**：封装线程名/TID 缓存（`thread_local`）、带启动同步语义的 `Thread`（创建后确保 `tid_` 可见）、基于 `std::mutex` + `std::condition_variable` 的 `CountDownLatch`。
- **文件位置**：`include/te/net/base/current_thread.h`、`thread.h`、`countdown_latch.h`、`src/base/*.cc`
- **测试验收**：多线程并发验证 `Tid()` 唯一性、`Thread` 异常安全析构与 `CountDownLatch` 同步，TSan 零告警。

### [x] F1.3 `LogStream` 与同步前端 `Logging`

- **目标**：实现定长栈缓冲区 `FixedBuffer<N>`、零动态分配格式化流 `LogStream`（支持整数/浮点/指针/`std::string_view`）以及日志级别过滤 `LOG_TRACE`..`LOG_FATAL`。
- **文件位置**：`include/te/net/base/log_stream.h`、`logging.h`、`src/base/log_stream.cc`、`logging.cc`
- **核心约束**：支持自定义 `OutputFunc` / `FlushFunc` 回调，便于挂载异步日志后端。
- **测试验收**：单测覆盖缓冲区截断边界、所有基本类型格式化与级别过滤。

### [x] F1.4 `WeakCallback`、`Singleton`、`ThreadLocal` 与 `ThreadLocalSingleton`

- **目标**：实现 `muduo/base` 常用的弱回调辅助器与线程局部/全局单例工具（零 Boost 依赖）。
- **文件位置**：`include/te/net/base/weak_callback.h`、`singleton.h`、`thread_local.h`、`thread_local_singleton.h`
- **测试验收**：单测验证 `WeakCallback` 在对象销毁后不触发调用、`ThreadLocal` 多线程隔离与析构回收。

### [x] F1.5 `BlockingQueue`、`BoundedBlockingQueue` 与通用 `ThreadPool`

- **目标**：使用 `std::deque` + 环形缓冲替代 `boost::circular_buffer`，实现阻塞队列与可配置队列上限的计算型 `ThreadPool`（区别于 `EventLoopThreadPool`）。
- **文件位置**：`include/te/net/base/blocking_queue.h`、`bounded_blocking_queue.h`、`thread_pool.h`、`src/base/thread_pool.cc`
- **测试验收**：多生产者/消费者压测零丢任务、有界队列满时正确阻塞、优雅 `Stop()` 无死锁（TSan 零告警）。

### [x] F1.6 `FileUtil`、`LogFile` 与双缓冲异步日志 `AsyncLogging`

- **目标**：实现带 64KB 用户态缓冲的 `AppendFile`（`FileUtil`）、按文件大小与按天滚动的 `LogFile`（**支持同秒多次滚动的序号后缀**；直接调用 `::gethostname`/`::getpid`）、以及 `AsyncLogging` 双缓冲后台写盘线程（**`Stop()` 持锁通知并在退出前排空剩余缓冲**，过载丢弃阈值可配置）。
- **文件位置**：`include/te/net/base/file_util.h`、`log_file.h`、`async_logging.h`、`src/base/*.cc`
- **测试验收**：单测覆盖同秒按大小连续滚动；4 线程并发写入 100 万条日志（关闭丢弃阈值模式）无丢失、停机完整 flush，TSan 零告警。

---

## Phase 2：Socket 封装与应用层 Buffer

### [x] F2.1 字节序工具 `Endian` 与 `InetAddress`（含 `getaddrinfo` `Resolve`）

- **目标**：封装主机/网络字节序转换与 IPv4/IPv6 `sockaddr_storage` 地址封装（解析 IP/Port、`ToIpPort()`、线程安全 POSIX `getaddrinfo` DNS 解析）。
- **文件位置**：`include/te/net/endian.h`、`inet_address.h`、`src/inet_address.cc`
- **测试验收**：单测覆盖 IPv4/IPv6 回环地址、任意地址、`ToIp()`/`ToPort()`/`ToIpPort()`、`Resolve("localhost")`。

### [x] F2.2 系统调用封装 `SocketsOps` 与 RAII `Socket`

- **目标**：封装非阻塞 `socket`/`bind`/`listen`/`accept4`/`connect`/`readv`/`write`/`shutdown`/`getsockname`/`SO_REUSEADDR`/`SO_REUSEPORT`/`TCP_NODELAY`/`SO_KEEPALIVE`/`SO_RCVBUF`/`SO_SNDBUF` 及自连接检测；严格按 `sa_family` 传递 `socklen_t`；**`Bind`/`Listen` 返回 `bool` + error 而非 `abort()`**。
- **文件位置**：`include/te/net/sockets_ops.h`、`socket.h`、`src/sockets_ops.cc`、`src/socket.cc`
- **测试验收**：单测验证非阻塞属性、端口占用非致命失败返回、`port == 0` 临时端口 `getsockname` 查询、ASan 下 IPv4 `Bind`/`Connect` 零越界读、fd 自动关闭无泄漏。

### [x] F2.3 可自动增长的 `Buffer`（含 `readv` 分散读与字节序整数 helper）

- **目标**：实现 `prependable`/`readable`/`writable` 三段式 `Buffer`，支持 `Retrieve`、`Append`、`Prepend`、`FindCRLF`、`EnsureWritableBytes`、`MakeSpace`、`PeekInt{16,32,64}`/`ReadInt{16,32,64}`/`AppendInt{16,32,64}`/`PrependInt{16,32,64}` 与 `ReadFd(int fd, int* saved_errno)`。
- **文件位置**：`include/te/net/buffer.h`、`src/buffer.cc`
- **核心约束**：对外不绑定任何协议头结构。
- **测试验收**：单测覆盖小包读写、整数字节序往返、触发内部搬移 vs 扩容、`Prepend` 边界、`socketpair` 模拟 >64KB 大包 `ReadFd`。

### [x] F2.4 `UdpSocket` 与组播选项封装（对齐 `md_gateway` 实际需求）

- **目标**：封装非阻塞 `SOCK_DGRAM` 套接字、`Bind`、`LocalAddress()`、`SendTo`、`RecvFrom`（支持 `MSG_DONTWAIT | MSG_NOSIGNAL`）、`SetReuseAddr`、`SetRcvBuf`/`SetSndBuf`、组播选项（`IP_MULTICAST_LOOP`、`IP_MULTICAST_TTL`、`IP_MULTICAST_IF`、`IP_ADD_MEMBERSHIP`）及挂载 `Channel` 到 `EventLoop` 的示例（示例待 Phase 3 `F3.1`/`F3.3` 完成后补充）。
- **文件位置**：`include/te/net/udp_socket.h`、`src/udp_socket.cc`
- **测试验收**：本地回环 UDP 单播/组播收发测试、`port == 0` 查询与非阻塞 `EAGAIN` 处理单测，无业务帧耦合。

---

## Phase 3：单线程 Reactor 核心（`EventLoop` + `Poller` + `TimerQueue`）

### [ ] F3.1 `Channel` 事件通道与 `Tie` 生命周期保护

- **目标**：封装单个 fd 及其关注事件/就绪事件与读、写、关闭、错误回调，支持 `Tie(const std::shared_ptr<void>&)` 弱引用锁存。
- **文件位置**：`include/te/net/callbacks.h`、`channel.h`、`src/channel.cc`
- **测试验收**：单测验证 `tie_` 对象销毁后回调不再执行、`EnableReading`/`DisableAll` 状态同步。

### [ ] F3.2 抽象 `Poller` 接口与 `EPollPoller` / `PollPoller` 实现

- **目标**：定义 `Poller` 纯虚接口（`Poll`/`UpdateChannel`/`RemoveChannel`/`HasChannel`），实现 `EPollPoller`（LT 模式、`kNew`/`kAdded`/`kDeleted`、`events_` 翻倍扩容）及 `PollPoller`（`pollfds_` 下标索引，**`RemoveChannel` 必须重置 `SetIndex(-1)`**）。
- **文件位置**：`include/te/net/poller.h`、`epoll_poller.h`、`poll_poller.h`、`src/poller.cc`、`src/epoll_poller.cc`、`src/poll_poller.cc`
- **测试验收**：使用 Poller 无关的行为测试集（add/modify/disableAll/re-enable/remove/re-add）在两种后端上同时通过；内部 `kNew`/`kAdded`/`kDeleted` 仅对 `EPollPoller` 断言。

### [ ] F3.3 `EventLoop`、跨线程 `eventfd` 唤醒、`LoopOnce` 与 `IgnoreSigPipe`

- **目标**：实现 `Loop()`、**`LoopOnce(int timeout_ms)`**（支持混合忙轮询场景如 `md_gateway`）、`Quit()`（**`std::atomic<bool> quit_` + 安全析构同步**）、`RunInLoop(cb)`、`QueueInLoop(cb)`、`AssertInLoopThread()`、`HasChannel()`、`QueueSize()`、`PollReturnTime()`、`eventfd` 唤醒通道、`DoPendingFunctors()` 及进程级 `IgnoreSigPipe`。
- **文件位置**：`include/te/net/event_loop.h`、`src/event_loop.cc`
- **测试验收**：覆盖同线程直接执行、跨线程排队唤醒、`LoopOnce(0)` 零超时、回调内再次 `QueueInLoop`、多线程并发 `Quit()` 与析构无竞争无死锁（TSan 零告警）、`SIGPIPE` 忽略验证。

### [ ] F3.4 `Timer`、`TimerId` 与基于 `timerfd(CLOCK_MONOTONIC)` 的 `TimerQueue`

- **目标**：统一使用**单调时钟**（`std::chrono::steady_clock` + `CLOCK_MONOTONIC`）实现一次性/周期性定时器，`EventLoop` 暴露 `RunAfter`/`RunEvery`/`Cancel`（可选wall-clock `RunAt`）；内部使用 `unique_ptr<Timer>`、`active_timers_`、`canceling_timers_` 与 `calling_expired_timers_`。
- **文件位置**：`include/te/net/timer_id.h`、`timer.h`、`timer_queue.h`、`src/timer.cc`、`src/timer_queue.cc`
- **测试验收**：单测覆盖多定时器同刻到期、周期定时器精度、跨线程增删、回调内自我 `Cancel` 安全性、Loop 未执行完即退出无内存泄漏（ASan）。

---

## Phase 4：多线程 Reactor 与 TCP 服务端 / 客户端

### [ ] F4.1 `EventLoopThread` 与 `EventLoopThreadPool`

- **目标**：实现工作线程创建并在线程内启动 `EventLoop` 的 RAII 封装（修复析构时 `loop_->Quit()` 与线程退出竞态），以及支持 Round-Robin 派发的 `EventLoopThreadPool`。
- **文件位置**：`include/te/net/event_loop_thread.h`、`event_loop_thread_pool.h`、`src/*.cc`
- **测试验收**：验证 `num_threads == 0` 退化为主线程、多 Sub Loop 轮询分配均匀、高频启停析构无悬挂线程与 TSan 告警。

### [ ] F4.2 `Acceptor`（含 EMFILE 空闲 fd 兜底与非致命 `Listen`）

- **目标**：封装监听 socket 的 `Channel` 接收循环，预留 `idle_fd_`（`/dev/null`）防止 `EMFILE` 导致 LT busy loop；提供 `LocalAddress()` 与返回 `bool` + error 的 `Listen()`。
- **文件位置**：`include/te/net/acceptor.h`、`src/acceptor.cc`
- **测试验收**：多客户端并发连接测试；`port == 0` 实际端口查询与端口冲突非致命报错测试。

### [ ] F4.3 `TcpConnection` 全生命周期、背压与缓冲发送

- **目标**：实现 `kConnecting`/`kConnected`/`kDisconnecting`/`kDisconnected` 状态机（**`std::atomic<State>`**）、`Send`（跨线程捕获 `shared_from_this()`；`Send(Buffer*)` 通过 `std::shared_ptr<Buffer>` 转移避免拷贝）、`Shutdown`、`ForceClose`/`ForceCloseWithDelay`、`StartRead`/`StopRead`、`SetTcpNoDelay`、`WriteCompleteCallback`、`HighWaterMarkCallback`、`SetContext(std::any)`。
- **文件位置**：`include/te/net/tcp_connection.h`、`src/tcp_connection.cc`
- **核心约束**：对外零业务耦合；连接销毁前必须安全完成 `ConnectDestroyed()`。
- **测试验收**：覆盖小包/大包背压、`StopRead`/`StartRead` 流量控制、跨线程 `Send`/`Shutdown`/`ForceCloseWithDelay`（TSan 零竞争）、客户端骤然断连（RST/EOF）、ASan 零泄漏。

### [ ] F4.4 `TcpServer` 多线程连接管理（含 `ThreadInitCallback` 与 `LocalAddress`）

- **目标**：整合 `Acceptor` + `EventLoopThreadPool` + `ConnectionMap`，提供 `SetThreadNum`、`SetThreadInitCallback`（供调用方绑核/设线程名）、`Start`（支持返回 `bool` + error）、`LocalAddress()`、`SetConnectionCallback`、`SetMessageCallback`、`SetWriteCompleteCallback`。
- **文件位置**：`include/te/net/tcp_server.h`、`src/tcp_server.cc`
- **测试验收**：EchoServer 在 1/4 IO 线程下并发压测，连接建立/断开计数严格一致，`ThreadInitCallback` 按线程数精确调用，TSan 零告警。

### [ ] F4.5 `Connector`（退避重连 + 取消定时器）与 `TcpClient`（C++20 兼容）

- **目标**：实现非阻塞 `connect`、`SO_ERROR` 检查、自连接处理、指数退避重连（`500ms -> 30s`，**持有并在 `Stop()` 时取消 `retry_timer_id_`**，回调捕获 `weak_ptr`/`shared_from_this()`）；`TcpClient` 析构**禁用 C++20 移除的 `shared_ptr::unique()`**。
- **文件位置**：`include/te/net/connector.h`、`tcp_client.h`、`src/connector.cc`、`src/tcp_client.cc`
- **测试验收**：服务端先起后停再启自动重连；快速 `Stop()`/`Restart()` 与连接进行中析构竞态测试（TSan 零告警、C++20 编译通过）。

---

## Phase 5：通用协议、基准测试与可选扩展

### [ ] F5.1 通用长度前缀分帧器（`LengthHeaderCodec`）

- **目标**：基于 `Buffer` 的 `PeekInt32`/`ReadInt32`/`PrependInt32` 提供 4 字节网络序长度头的纯字节流编解码示例。
- **文件位置**：`include/te/net/codec/length_header_codec.h`、`tests/net/codec_test.cc`
- **测试验收**：随机拆分 1 字节～4KB 喂入 `Buffer`，解码结果与原消息 100% 一致。

### [ ] F5.2 Ping-Pong 吞吐与延迟基准测试

- **目标**：构建 Echo/Ping-Pong benchmark，测量不同线程数与消息尺寸下的吞吐（MB/s, QPS）与 P50/P99 延迟。
- **文件位置**：`tests/bench/pingpong_server.cc`、`pingpong_client.cc`
- **测试验收**：记录基线数据，作为后续 `io_uring` 后端或接入 `gateway` 的对比基准。

### [ ] F5.3 独立性与可集成性验收

- **目标**：验证 `common/net/` 在完全不引用上层目录的情况下可被 C++17 与 C++20 外部测试工程独立链接使用。
- **测试验收**：编写独立的 `CMake` 消费示例测试，同时确认 `grep` 无任何业务头文件引用。

### [ ] F5.4 轻量级 HTTP/1.1 服务端（`HttpContext`/`HttpRequest`/`HttpResponse`/`HttpServer`）

- **目标**：参考 `muduo/net/http/` 提供零业务耦合的基础 HTTP 解析与响应服务（**补齐原版未实现的 `Content-Length` POST body 解析**），便于未来对接健康检查或 Prometheus `/metrics`。
- **文件位置**：`include/te/net/http/`、`src/http/`、`tests/net/http_test.cc`
- **测试验收**：覆盖 GET/POST 请求行/请求头/`Content-Length` 请求体分片解析、Keep-Alive 连续请求复用、400 畸形请求响应。

### [ ] F5.5（扩展预留）`IoUringPoller` 后端

- **目标**：在 `Poller` 接口稳定后，按需新增 `io_uring` 后端（用于与 `EPollPoller` / `PollPoller` 对比压测）。
- **测试验收**：待前 5 个 Phase 稳定后按独立计划细化。
