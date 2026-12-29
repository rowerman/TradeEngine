# TradeEngine Workspace

本仓库包含两个相互解耦的核心大模块——**分布式 Raft 存储 (`raft_storage/`)** 和 **低延迟交易引擎 (`trade_engine/`)**，以及供两者共同复用的 **公共基础层 (`common/`)**。

---

## 一、目录结构与职责

```text
TradeEngine/
├── common/                        # 公共基础层（无业务耦合，供存储层与交易引擎共用）
│   ├── common_ds/                 # 通用无锁/并发/基础数据结构库（header-only）
│   ├── coro/                      # 轻量级 C++20 无栈协程库 te::coro（零 Boost，零业务耦合）
│   ├── io_uring/                  # 零依赖原生 Linux 异步 I/O 引擎 te::io_uring（C++17 核心，兼容 C++20）
│   ├── net/                       # 轻量级 Reactor 网络库 te::net（C++17 核心，兼容 C++20，零 Boost）
│   ├── rpc/                       # 协程化异步 RPC 框架 te::rpc（C++20，基于 te::net + te::coro）
│   ├── sbe/                       # 零拷贝 SBE 二进制编解码库 te::sbe（C++20 header-only）
│   ├── tcmalloc_lite/             # 简化版 TCMalloc 分层内存分配器 te::mem（C++17 核心，兼容 C++20）
│   ├── telemetry/                 # 低开销延迟采集、HDR 直方图与 Prometheus HTTP Metrics
│   └── tracing/                   # 纳秒级无锁 Flight Recorder 与链路追踪 te::tracing_core / te::tracing
├── raft_storage/                  # 分布式 Raft 存储大模块
│   ├── RaftKV/                    # 基于 Raft + LSM-Tree 的分布式 KV 存储节点（C++17）
│   ├── RaftPD/                    # Placement Driver：元数据、分片调度、TSO 与租约服务（C++17）
│   └── RaftProxy/                 # 无状态事务代理：RESP 协议、MVCC 2PC、协程执行（C++20）
├── trade_engine/                  # 低延迟交易引擎大模块（C++20）
│   ├── trading_common/            # 交易领域公共契约（类型、定点数、事件协议等）
│   ├── AlgoEngine/                # 算法交易与智能拆单引擎 algo::engine（C++20）
│   ├── BacktestEngine/            # 事件驱动量化回测引擎 backtest::engine（C++20）
│   ├── MatchEngine/               # 核心撮合引擎（订单簿、集合竞价、分片、快照与 HA 租约）
│   ├── PretradeRisk/              # 盘前风控网关（余额、涨跌停、价格笼子、频率、自成交等规则）
│   ├── FeedHub/                   # 行情接入与聚合（L2 订单簿、K 线聚合、缺口检测与恢复）
│   ├── MarginClearing/            # 保证金、实时风险度与多资产清算引擎 margin::clearing（C++20）
│   ├── MarketMaker/               # 策略 SDK 与 Avellaneda-Stoikov 做市引擎 mm::market_maker（C++20）
│   ├── OmsLedger/                 # 订单管理系统与清算账本（状态机、幂等、异步持久化、EOD 对账）
│   ├── Surveillance/              # 旁路异常交易监控与合规审计引擎 surveillance::engine（C++20）
│   ├── event_bus/                 # 基于共享内存的定序事件总线与回放器
│   ├── gateway/                   # 对外二进制网关（订单网关、行情网关、Drop-Copy、会话限流）
│   └── bridge/                    # 交易运行时编排、回放驱动、系统不变量审计与集成入口
├── docs/                          # 项目文档与模块说明
├── refine/                        # 架构演进设计记录与特征记录
├── AiRecord/                      # 变更计划与记录归档
├── CMakeLists.txt                 # 根构建入口（默认构建 common_ds + trade_engine/bridge）
├── CMakePresets.json              # debug / asan / tsan 构建与测试预设
└── CHANGELOG.md                   # 变更日志
```

### 依赖方向原则

```text
common/ (common_ds, coro, io_uring, net, rpc, sbe, tcmalloc_lite, telemetry, tracing)
   ▲                  ▲
   │                  │
raft_storage/  ◄──  trade_engine/
```

- `common/` **不得**反向依赖 `raft_storage/` 或 `trade_engine/`（`telemetry` 仅保留可选的历史 C++20 `trading_common` 依赖）。
- `raft_storage/` 生产代码**不得**依赖 `trade_engine/`。
- `trade_engine/` 通过各自模块的 `integration/` / `storage/` 适配器层按需依赖 `raft_storage/`。

---

## 二、`common/common_ds/` 公共数据结构清单

`common/common_ds/` 采用 C++17 核心 + C++20 通道扩展的双 target 设计：

- **`common_ds::common_ds`（C++17 兼容，可供 `RaftKV` / `RaftPD` 及所有 C++20 模块直接复用）**
  - `common_ds/spin_wait.h`：`SpinWait`、`CpuRelax` 分级自旋/忙等退避策略
  - `common_ds/spsc_ring_buffer.h`：`SpscRingBuffer<T, Capacity>` 有界无锁单生产者单消费者环形队列
  - `common_ds/lock_free_mpsc_queue.h`：`LockFreeMpscQueue<T, Capacity>` 有界无锁多生产者单消费者队列（Vyukov sequence slot）
  - `common_ds/blocking_mpsc_queue.h`：`BlockingMpscQueue<T>` 无界阻塞多生产者单消费者队列（支持超时批量弹出）
  - `common_ds/broadcast_ring_buffer.h`：`BroadcastRingBuffer<T, Capacity>` 有界无锁单生产者多消费者（SPMC）广播环形队列（独立游标 + 覆盖检测）
  - `common_ds/double_buffer.h`：`DoubleBuffer<T>` 读多写少无锁双缓冲（`ReadGuard` + `SpinWait` 写门控）
  - `common_ds/fixed_object_pool.h`：`FixedObjectPool<T, Capacity>` 基于 PMR 预分配与侵入式空闲链表的固定容量对象池
  - `common_ds/sliding_window_counter.h`：`SlidingWindowCounter` 1ms 环形桶滑动窗口计数器
  - `common_ds/token_bucket_rate_limiter.h`：`ThreadSafeTokenBucket`（线程安全浮点版）与 `NanotokenBucket`（单线程纳令牌整数版）
  - `common_ds/lru_cache.h`：`ByteWeightedLRUCache` 按近似字节容量淘汰的线程安全 LRU 缓存
- **`common_ds::channels`（C++20 扩展）**
  - `common_ds/channel_concepts.h`：`InputChannel`、`OutputChannel` concept
  - `common_ds/inproc_channel_adapter.h`：`InProcQueueAdapter<Queue>` 进程内队列统一适配器

各业务模块原有的同名头文件（如 `matchcore/common/spsc_queue.h`、`raftkv/common/mpsc_queue.h`、`feedhub/bus/broadcast_ring_buffer.h`、`riskgate/common/double_buffer.h` 等）均已保留为轻薄转发层（`using` 别名），避免重复实现的同时保持现有调用代码兼容。

---

## 三、`common/net/` 轻量级 Reactor 网络库（`te::net`）

`common/net/` 参考 `muduo` 的 One Loop Per Thread + Reactor 架构，采用 **C++17 核心（兼容 C++20 编译与链接）、零 Boost、零业务耦合** 设计，已完成 Phase 0–5（`F0.1`–`F5.4`）全部特性与验收（详见 [net_technical_design.md](common/net/net_technical_design.md) 与 [net_feature_record.md](common/net/net_feature_record.md)）：

- **基础工具与异步日志（`include/te/net/base/`）**：`NonCopyable`/`Copyable`/`Timestamp`、`CurrentThread`/`Thread`/`CountDownLatch`、`LogStream`/`Logging`、`WeakCallback`/`Singleton`/`ThreadLocal`/`ThreadLocalSingleton`、`BlockingQueue`/`BoundedBlockingQueue`/`ThreadPool`、`FileUtil`/`LogFile`/`AsyncLogging`（支持同秒滚动后缀与停机完整排空）。
- **Socket 与缓冲（`include/te/net/`）**：`Endian`/`InetAddress`（POSIX `getaddrinfo` 解析）、`SocketsOps`/RAII `Socket`（非致命 `Bind`/`Listen`）、`Buffer`（`readv` 分散读与字节序整数工具）、`UdpSocket`（非阻塞收发与 IPv4 组播选项）。
- **Reactor 核心**：`Channel`（`Tie` 弱引用生命周期保护）、`Poller` 接口与 `EPollPoller`/`PollPoller` 双后端、`EventLoop`（`std::atomic<bool> quit_`、`eventfd` 唤醒、`LoopOnce`、`IgnoreSigPipe`）、基于 `timerfd(CLOCK_MONOTONIC)` 的单调时钟 `TimerQueue`。
- **多线程 TCP 抽象**：`EventLoopThread`/`EventLoopThreadPool`（含 `DrainWorkers`）、`Acceptor`（`EMFILE` 空闲 fd 兜底）、`TcpConnection`（原子状态机、零拷贝 `Send(Buffer*)`、背压与 `ForceCloseWithDelay`）、`TcpServer`（`ThreadInitCallback` 与安全析构排空）、`Connector`/`TcpClient`（指数退避重连、取消 `retry_timer_id_`、禁用 C++20 已移除的 `shared_ptr::unique()`）。
- **通用协议与基准**：`LengthHeaderCodec`（4 字节网络序长度前缀，溢出安全校验）、`HttpContext`/`HttpRequest`/`HttpResponse`/`HttpServer`（含 `Content-Length` POST body 分片解析、Keep-Alive 流水线、CRLF/头名校验与拒绝不支持的 `Transfer-Encoding`）、`tests/bench/pingpong_{server,client}.cc` 吞吐与延迟基准测试。
- **验收状态**：**22/22 测试** 在 Debug C++17、ASan+UBSan+LSan、TSan（`setarch x86_64 -R`）、Release C++20 下零警告通过；`EventLoop` 已提供最小 `PollerFactory` 注入缝隙，并由 `common/io_uring/adapters/net_io_uring_poller.h` 完成可选 `IoUringPoller` 适配器联调。

---

## 四、`common/coro/` 轻量级 C++20 无栈协程库（`te::coro`）

`common/coro/` 提供 **C++20、零 Boost、零反向业务依赖** 的无栈协程基础设施，已完成 Phase 0–4（`F0.1`–`F4.2`）及高价值代码审查收尾（详见 [coro_technical_design.md](common/coro/coro_technical_design.md)、[coro_feature_record.md](common/coro/coro_feature_record.md) 与 [review_suggestions.md](common/coro/review_suggestions.md)）：

- **核心原语**：`Task<T>` / `Task<void>` / `Task<T&>`（`TaskBase` 去重、`protected` 析构、对称转移与 `thread_local` Trampoline 防爆栈兜底）、`Generator<T>`（C++20 `input_iterator` / `view` 契约，仅保留 `iterator_concept`）。
- **驱动器与执行器**：`SyncWait`（持锁 `cv_.notify_one()`）、`Executor` / `InlineExecutor` / `SwitchTo`、`ThreadPoolExecutor`（支持优雅排空与自 `detach` 停止）。
- **回调桥接与结构化并发**：`FromCallback`（三态单写者原子状态机、`SetException(nullptr)` Release 安全早退）、协作式取消（`CancellationSource` / `FromCancellableCallback` / `WaitForCancellation`）、`AsyncScope`（先构造挂起帧再加锁计数，自销毁帧）。
- **组合子与同步原语**：`WhenAll`（异构/同构）、`AsyncEvent`（manual-reset 无锁事件）、`AsyncMutex`（双链表 FIFO 防饥饿异步互斥锁）、`AsyncChannel<T>`（预分配定长环形缓冲有界 MPMC 通道）。
- **验收状态**：**15/15 测试** 在 Debug、ASan+UBSan、TSan 三种配置下全部通过，包含基准测试（`tests/bench/coro_bench.cc`）与 Mock EventLoop 零反向依赖联调测试。

---

## 五、`common/tcmalloc_lite/` 简化版 TCMalloc 分层内存分配器（`te::mem`）

`common/tcmalloc_lite/` 参考 `google/tcmalloc` 的经典三层缓存架构，采用 **C++17 核心（兼容 C++20）、零业务耦合、Linux 4KB 页对齐（`kPageShift = 12`）、`noexcept` 释放契约** 设计，已完成 Phase 0–4（`F0.1`–`F4.2`）全部特性与审查验收（详见 [tcmalloc_lite_technical_design.md](common/tcmalloc_lite/tcmalloc_lite_technical_design.md) 与 [tcmalloc_lite_feature_record.md](common/tcmalloc_lite/tcmalloc_lite_feature_record.md)）：

- **OS 虚拟内存与内部基座**：Linux `mmap`/`munmap` 封装（`SystemAlloc`/`SystemAllocAligned`/`SystemFree`，严格检查 `MAP_FAILED`、无前置 header 过对齐修剪、ASan `unpoison` 保护）、直接走 `SystemAlloc` 的内部定长 `ObjectPool<T>`（零递归 `new`/`malloc`）。
- **大小类与核心结构**：208 桶分段对齐 `SizeClass`（`[1, 256KB]`，`> 128B` 内部碎片率 ≤ 12.5%）、UBSan 安全 `std::memcpy` 侵入式 `FreeList`、内嵌哨兵双向循环 `SpanList`、3 层懒分配原子 `RadixPageMap`（`12+12+12` 位，LA57 48-bit 防护，`TrySet`/两阶段 `TrySetRange` OOM 回滚）。
- **三层缓存与大对象路径**：`ThreadCache`（TLS 无锁快路径、独立 `thread_local bool tls_destroyed` 安全析构、消费端批回收增长）→ `CentralCache`（208 桶细粒度锁、RAII `RelockGuard`、非整除安全切分）→ `PageCache`（永久单例、非递归 `NewSpanLocked`、前后页合并与零分配 `UpdateExisting`、超大 Span 先 `Erase` 再释放）。
- **对外 API 与适配器**：`Allocate`/`AllocateAligned`/`noexcept Deallocate`/`DeallocateAligned`/`GetStats`（头文件零内部类型泄漏）、`TcMallocResource`（`std::pmr::memory_resource` 适配器，始终对齐分配）与通用 `ObjectAllocator<T>`（异常安全构造 + `noexcept Release`）。
- **验收与基准**：**12/12 测试** 在普通、ASan+UBSan、TSan（`setarch x86_64 -R`）下零警告通过；Release 基准测试（`tests/bench/tcmalloc_lite_bench.cc`）8 线程 `fixed_64b` 达 **352.1 M ops/sec**（`glibc_malloc` 的 1.71×、`pmr_new_delete` 的 2.66×），跨线程释放 `cross_thread_free` 达 **22.3 M ops/sec**（P50 677 ns/batch）。

---

## 六、`common/io_uring/` 原生 Linux 异步 I/O 引擎（`te::io_uring`）

`common/io_uring/` 基于 **纯原生 Linux syscall + `mmap`** 构建（**零 `liburing`、零 Boost、零反向业务依赖**），采用 **C++17 核心（兼容 C++20）**，已完成 Phase 0–4（`F0.1`–`F4.4`）全部 19 个特性与五配置验证（详见 [io_uring_technical_design.md](common/io_uring/io_uring_technical_design.md) 与 [io_uring_feature_record.md](common/io_uring/io_uring_feature_record.md)）：

- **基座与核心环（Phase 0–1）**：自有 `Opcode` 枚举与显式映射、`CapabilityProbe`、单/双 `mmap` 兼容与 `__atomic_*` 环形指针、`RingToken` 析构顺序守卫、`Sqe`/`SqeBuilder` 与 `(slot, generation)` `user_data` 编码、`CqeView` 批量收割与 `CQ_OVERFLOW` 冲刷、`IoUring` 参数互斥校验与绝对 deadline 超时。
- **文件 I/O 与注册资源（Phase 2）**：`Read`/`Write`/`Readv`/`Writev`/`Fsync`/`Fdatasync`、`FixedBuffers`（`RingToken` 与在途计数守卫）、`FixedFiles`（稀疏槽初值 `-1` + direct close）、`Timeout`/`LinkTimeout`/`Cancel` 控制操作。
- **网络 I/O 与高级特性（Phase 3）**：基础 Socket 异步 I/O 与 `PollAdd`/`PollRemove`（含大端 `poll32_events` 半字交换）、`IORING_ACCEPT_MULTISHOT` 与 `POLL_ADD + IORING_POLL_ADD_MULTI`、`SQPOLL` 模式与 `seq_cst` 防丢唤醒屏障、`ProvidedBufferRing`（`RingToken` 守卫 + `const`/`non-const` 读写分离）、`IORING_OP_MSG_RING` 跨环唤醒。
- **生态适配与基准（Phase 4）**：可选 header-only `te::net::IoUringPoller` 适配器（`common/io_uring/adapters/net_io_uring_poller.h`，零核心库耦合）、`AsyncWalWriter` 演示组件（含短写残余字节补写、`needs_sync_` 与 `poisoned_` 保护）、`epoll` vs `io_uring` TCP 回环 Ping-Pong 与 WAL `fdatasync` 基准（`tests/bench/io_uring_bench.cc`）。
- **验收状态**：**13/13 测试** 在 Debug C++17、ASan+UBSan、TSan（`setarch x86_64 -R`）、Release C++17、Release C++20 五配置下零警告通过；`ldd` 仅链接 `libstdc++`/`libc`/`libm`/`libgcc_s`。Release `-O3` 单线程 256B TCP Ping-Pong 达 **120.4k QPS**（`epoll` 83.0k，P50 8.01 µs vs 11.56 µs）；4 线程 4KB 达 **2.47 GB/s**。注：当前宿主机 `6.8.0-155-generic` 对 `io_uring_register` op 22–26 返回 `-EINVAL`，F3.4 live `pbuf_ring` 用例优雅 `[SKIP]`。

---

## 七、`common/sbe/` 零拷贝 SBE 二进制编解码库（`te::sbe`）

`common/sbe/` 为 **C++20、纯 header-only（`INTERFACE` target `te::sbe`）、零外部依赖、零堆分配、零异常热路径、零反向业务耦合** 的二进制编解码库，已完成 Phase 0–4（`F0.1`–`F4.3`）全部 16 个特性与独立代码审查 P2 收口（详见 [sbe_technical_design.md](common/sbe/sbe_technical_design.md) 与 [sbe_feature_record.md](common/sbe/sbe_feature_record.md)）：

- **基座与基本类型（Phase 0–1）**：字节序与防 sNaN 未对齐标量访问（`std::memcpy` + 整数侧 `ByteSwap` + 主机序 `std::bit_cast`）、8B `MessageHeader`、`DecoderCursor`/`EncoderCursor`/`FixedBlock`（减法防溢出边界校验）、`FieldDesc`/`FixedAscii`/`ScaledDecimal<Scale>`（`__int128` 乘除与除零/溢出检查）、`BitSetView<Bits>` 零拷贝位域标志。
- **复合结构与 Schema 演化（Phase 2）**：`RepeatingGroupReader`/`Writer`（区分扁平 `O(1)` 跳过与嵌套顺序游标 + `kMaxGroupDepth = 8` 上限）、`VarDataReader`/`Writer`（2B/4B 长度前缀 + 减法防溢出）、`acting_version`/`acting_block_length` 前后向版本演化（先判版本防误读旧版 padding）、编译期 `SchemaBounds` 与 `(schema_id, template_id)` 唯一性 `TemplateDispatcher`。
- **完整性校验与批量帧（Phase 3）**：内置独立 Castagnoli CRC32C（`#if defined(__x86_64__)` + `__attribute__((target("sse4.2")))` 隔离）、冻结 24B 小端 `EnvelopeCodec`（CRC32C 置零覆盖 `header || payload`、粘包/半包 `kNeedMoreData`、防 `flags` bit0 剥离校验）、零拷贝 `BatchFrameCodec`（支持 `Append`/`AppendEncoded` 与只读单遍迭代）。
- **验收与基准（Phase 4）**：**15/15 测试** 在 Debug 与 ASan+UBSan 下零警告通过（含 `gateway::wire` 10,000 订单 + 10,000 多档 L2 快照字段级语义对照与 1,000,000 次固定种子 Fuzz）；Release 优化构建 `te_sbe_bench` 验证 `te::sbe` 热路径 **0/0 堆分配**（带启动自检），`NewOrderMessage`（含校验）`35.51 / 25.31 ns` vs `gateway::wire` `326.74 / 323.48 ns`（注：`te::sbe` 用小端 + CRC32C，`gateway::wire` 用大端 + IEEE CRC32，两者不可混用）。

---

## 八、`common/tracing/` 纳秒级无锁 Flight Recorder 与链路追踪（`te::tracing`）

`common/tracing/` 采用 **C++17 核心（`te::tracing_core`）+ C++20 扩展（`te::tracing`）** 分层，严格遵守 **热路径零锁零堆分配、drop-newest、零反向业务耦合** 约束，已完成 Phase 0–4（`F0.1`–`F4.3`）全部 16 个特性与热路径性能优化（详见 [tracing_technical_design.md](common/tracing/tracing_technical_design.md) 与 [tracing_feature_record.md](common/tracing/tracing_feature_record.md)）：

- **基础契约与无锁采集（Phase 0–1）**：64B `TraceRecord` 与 128B 防撕裂 `RingSlot`、`TraceIdGenerator`（`[node/pid 16b | thread_epoch 16b | seq 32b]` + `InitNodeId`）、`TraceClock`（`invariant_tsc` + Linux `clocksource == "tsc"` 探测与 `CLOCK_MONOTONIC_RAW` 回退）、堆分配 `ThreadTraceBuffer`（`shared_ptr` + `epoch` 安全注销）、`RecorderAggregator`（watermark 重排窗口 + `idle_grace`）、`FlightRecorder`（`StopAndFlush()` 先 `join` 后排空，无 SIOF）。
- **环形存储与埋点（Phase 2）**：`MmapRingFile` 单一原子 `write_index` 与 64 位原子载荷防撕裂、`SIGKILL` 崩溃保留/损坏槽位校验与可选 `msync`、`RollingFileSink` 配额滚动归档、协程安全 `ScopedSpan`（显式 `parent_span_id`）与 `TE_TRACING_ENABLED=0` 零副作用裁剪宏。
- **传播、解码与归因（Phase 3）**：24B `trivially_copyable` `TraceContext` 与显式小端序列化、`TraceDecoder` + `te_trace_dump` CLI（64 位整数字符串化防 JS 精度丢失、严格 RFC 8259 转义、微秒 `ts` + `args.timestamp_ns`）、`SegmentAttribution` 调用树重建（剔除孤儿/重复/倒序/元数据不匹配/未知 `phase` 并计入 `incomplete_traces`，计算 P50/P99/P99.9 与 Top-N）。
- **示例、基准与热路径优化（Phase 4）**：`OMS → Risk → Match → Egress` 10,000 笔订单四阶段流水线示例、`RaftProxy → RaftKV` 双进程 `fork()` 跨节点 RPC 透传示例、`te_tracing_bench_{enabled,disabled}` 五模式基准。Release `-O3` / Debug / ASan+UBSan / TSan 均 **20/20 测试通过**（`-DTE_TRACING_ENABLED=OFF` **18/18 通过**）；热路径优化（内联 `IsAnyRecorderRunning()` 快路径 + 消除 `shared_ptr` 引用计数拷贝）将 `runtime disabled` 降至 **1.190 ns/ev**（median，**2.62× 提速**），`full enabled` 在无 `invariant_tsc` 的 KVM 虚机上为 **80.167 ns/ev**（median，零丢包）。

---

## 九、`common/rpc/` 协程化异步 RPC 框架（`te::rpc`）

`common/rpc/` 基于 **C++20** 与既有 **`common/net`（`te::net`）+ `common/coro`（`te::coro`）** 构建，严格遵守 **零 Boost、零业务耦合、零改动既有模块** 约束，已完成 Phase 0–4（`F0.1`–`F4.4`）全部 18 个特性与四配置验收（详见 [rpc_technical_design.md](common/rpc/rpc_technical_design.md) 与 [rpc_feature_record.md](common/rpc/rpc_feature_record.md)）：

- **协议与竞态安全桥接（Phase 0–1）**：24B 大端 `RpcFrameHeader` + 独立 CRC32C、零多余拷贝 `RpcCodec`（超限 `ForceClose()`）、`EventLoopExecutor`（`LoopAlive` 守卫 + `DropGuard` + `Invalidate() → drain → Quit()`）与取消安全 `AsyncSleep`、`PendingCallTable` 单控制块与四方竞态保护、`RpcChannel` 全双工多路复用（默认 `TCP_NODELAY`、心跳前置分流）。
- **服务端运行时（Phase 2）**：`RpcServer` 启动后不可变 `MethodRegistry`（零锁访问）、`EventLoop ↔ ThreadPoolExecutor` 业务卸载、原子准入门控 `admit_state_` + 幂等 `StopAndDrain()`（保持 `TcpServer` 存活至 `AsyncScope::Join()` 完毕）、心跳探活/空闲回收与 TCP 级滞回背压（`StopRead()`/`StartRead()` + `output_buffer_` 水位）。
- **客户端连接池与集群容错（Phase 3）**：`RpcClient`（复用 `TcpClient::EnableRetry()`，总超时 `ceil<milliseconds>` 防 `0ms` 挂起）、`ConnectionPool`（单 `EventLoop` 归属、`owner_thread_id_` 校验、语义错误过滤与在途探活取消排空）、`RetryPolicy`（每次重试新 `req_id`、`AsyncSleep` 非阻塞退避与预算扣减、非幂等绝不重试）、`CircuitBreaker`（单探测 `HalfOpen`、`Permit`/`epoch_` 防迟到回包污染、忽略语义错误与 `kCircuitOpen`）与 `RoundRobin`/`LeastInflight` 负载均衡（含 `InflightGuard`）。
- **压测、基准与验收（Phase 4）**：100,000 次五方竞态压测（回包/超时/取消/断线/Loop 退出，TSan/ASan 零告警）、3 节点故障转移与 10× 突发背压集成测试、Release `-O3` 基准测试 `te_rpc_bench`（4 线程 `c=64` 256B 达 **423,053.8 req/s**、P99 **188.8 µs**，全 12 档 0 错误且无 40ms delayed-ACK 尾延迟）。Debug / ASan+UBSan / TSan / Release 均 **13/13 测试通过**，独立外部 CMake 工程零业务依赖 51/51 零警告编译运行通过。

---

## 十、`trade_engine/AlgoEngine/` 算法交易与智能拆单引擎（`algo::engine`）

`trade_engine/AlgoEngine/` 基于 **C++20**、仅单向链接 `trading_common::trading_common` 构建（不反向依赖 `BacktestEngine`/`MarketMaker`/`common/sbe`），已完成 Phase 0–4（`F0.1`–`F4.4`）全部 18 个特性与验收（详见 [algo_engine_technical_design.md](trade_engine/AlgoEngine/algo_engine_technical_design.md) 与 [algo_engine_feature_record.md](trade_engine/AlgoEngine/algo_engine_feature_record.md)）：

- **领域契约与运行内核（Phase 0–1）**：抽象注入接口（`IOrderSender`/`IMarketDataView`/`IClock`）、方向性 tick 舍入（`FloorPriceToTick`/`CeilPriceToTick`/`ClampPriceToBounds`）、跳过午休的连续交易时间映射、`ParentOrderManager`（五桶严格守恒不变量 + 买单零股残量终态 `kCompletedWithResidue` + 卖单零股尾单）、`ChildOrderTracker`（无 `cum_qty` 协议下 `(child_id, trade_id)` 幂等去重 + `leaves_qty` 交叉校验 + `kCancelReject` 防御 + `kPendingNew` 延迟撤单）、`HierarchicalTimerWheel`（3 级固定槽位 L0/L1/L2，`< 100 KiB` 覆盖全天）及 `AlgoEngine` 运行时控制。
- **五大执行算法（Phase 2–3）**：`TwapExecutor`（连续时间片 + 可复现种子扰动）、`VwapExecutor`（A 股 U 型分时曲线 + `max_catchup_participation` 追赶上限）、`PovExecutor`（累计他方成交量口径 `cum_other_volume` 剔除自成交 + 在途活跃量扣减）、`IcebergExecutor`（严格露单上限 `display_qty` + 随机抖动与补单轮次限制）、`SniperExecutor`（L2 盘口精准触价 `price == top_price` 发出 `kIOC` 扫单，双向涨跌停防护）。
- **追价、独立风控与 TCA（Phase 3）**：`ChasePolicy`（`kPassive → kMid → kCross` 三级方向性追价阶梯，防 `CeilPriceToTick` 溢上限价钳制）、独立 `RiskGuard`（断线冻结、连续拒单退避/熔断、撤单比熔断、价格偏离熔断，统一 `double` 精度比较防边界误熔断）、`ExecutionMetrics`（统一成本符号“正=不利成本/滑点，负=改善”，开盘 `arrival_price` 回退、VWAP 偏差与实施差额 IS 归因，饱和安全累加）。
- **压测、基准、联调与恢复（Phase 4）**：100,000 事件随机竞态不变量 Fuzz 测试（含逐事件子单快照与父单五桶对账）、U 型量曲线合成行情基准（`algo_quality_bench`：POV 剔除自成交 `+0.00%` vs 朴素口径 `+32.32%`）、`gateway::protocol` 薄适配器回环联调测试（零修改 `gateway/` 源码，覆盖 `order_id` 回填、`leaves_qty` 校验、半包/CRC 损坏与 `kCancelReject`）、以及原子断线快照恢复 API（`RestoreAccounting`/`ImportSnapshots`/`ImportChildSnapshots`，强异常安全与防溢出/回绕校验）。
- **验收状态**：Debug 与 ASan+UBSan 双预设均 **258/258 测试通过**（零警告、零内存/UB 告警）。

---

## 十一、`trade_engine/BacktestEngine/` 事件驱动量化回测引擎（`backtest::engine`）

`trade_engine/BacktestEngine/` 基于 **C++20**、仅单向链接 `trading_common::trading_common` 构建（`Threads::Threads` 为 `PRIVATE`，可选开关 `BACKTEST_ENABLE_MATCHCORE_CROSS_CHECK` 仅在测试层链接 `matchcore::matchcore`），已完成 Phase 0–4（`F0.1`–`F4.3`）全部 17 个特性与集中 P2 清理（详见 [backtest_engine_technical_design.md](trade_engine/BacktestEngine/backtest_engine_technical_design.md)、[backtest_engine_feature_record.md](trade_engine/BacktestEngine/backtest_engine_feature_record.md) 与 [deferred_p2_backlog.md](trade_engine/BacktestEngine/deferred_p2_backlog.md)）：

- **因果时钟与策略契约（Phase 0）**：`IStrategy`/`IStrategyContext`（`OnPreOpen`/`OnBook`/`OnTrade`/`OnBar`/`OnOrderUpdate`/`OnFill`/`OnEndOfDay`）与全序最小堆 `(ts_ns, priority, seq)`（`kPreOpenRoll < kReportDeliver < kCancelArrive < kOrderArrive < kMarketTick < kPostCloseEod`），`kMaxBookDepth = 10` 对齐仓库 L2 Top-10 规范，契约强制覆盖 `submit_ts_ns` 与 `client_order_id` 严防前视偏差。
- **多源数据、延迟竞态与定点风控费用（Phase 1）**：`CsvBarFeed`（固定 10 列零逐行分配 + 完整 OHLC/涨跌停校验）、`BinaryTickFeed`（`static_assert` 小端序与批量连续写入）、`DailyBarSourceAdapter`（适配 `trading::IDailyBarSource` 与 `SymbolCodeMap`）、`MultiSymbolMerger`（k 路最小堆 `O(标的数)` 流式归并）与只读 `ImmutableMarketDataset`、`LatencyModel`（饱和时间戳算术 + `pending_cancels_` 同刻撤单竞态防护）、`__extension__ __int128` `FeeModel`（按单累计最低 5 元佣金、卖方单边印花税、向上取整到分、`std::optional` 溢出防护）与涨跌停排队/拒单区分。
- **撮合内核、双重冻结账本与并行扫描（Phase 2）**：`BarMatcher`（严格 `bar.ts_ns > submit_ts_ns`、`open` 改善、成交量参与率上限、封板禁成）、`L2QueueMatcher`（Taker 扫盘、IOC/FOK、Maker 累计 `queue_ahead`、价格穿透全成、撤单按 `denom = max(old_qty, queue_ahead)` 折减、己方撤单扣减后排幽灵排队）、`SlippageModel`（零滑点/固定 bps/平方根冲击，`ADV == 0` 回退保守上限，买 `CeilPriceToTick`/卖 `FloorPriceToTick`）、`SimPortfolio`（现金与可卖持仓双重冻结、T+1/T+0 日切、可选融券做空与跨零成本重置）及 `ParameterSweep`（多线程零拷贝共享 `ImmutableMarketDataset`，结果按 `param_index` 归集）。
- **绩效归因、报告导出、样本外切分与示例策略（Phase 3）**：`PerformanceAnalyzer`（`rf`、年化 `252`、总样本 `N` 分母 Sortino、Calmar、双边换手率 `2 * mean_equity`）、零外部依赖 RFC 8259 JSON/CSV `ReportExporter`、`WalkForwardSplit`（严格半开 `[start, end)` `O(log N + K)` 切片 + OOS 衰减比），以及 `DualMaStrategy` 与 `L2ImbalanceStrategy`。
- **交叉校验、基准与验收（Phase 4）**：可选链接真实 `matchcore::matchcore` `OrderBook<256>` 的 `CrossCheckTest`（**3/3** 成交价量与净值守恒 100% 吻合）；Release `-O3` `backtest_bench` 单核回放达 **12.24 M ticks/sec**，4 核 `ParameterSweep` 加速比 **3.87×**（checksum 比特级一致），Peak RSS **362.12 MiB**。Debug / ASan+UBSan 均 **173/173** 通过，TSan（`setarch -R`）`ParameterSweepTest` **8/8** 通过。

---

### `raft_storage/RaftKV/` 时序存储与压缩增强（`refine/20261225_raftkv_ts`）

在既有 **C++17 `RaftKV`** 内部完成 Phase 0–4（`F0.1`–`F4.2`）全部 16 个特性（零 C++20 污染、完整保留 `Crc32()` 不变、兼容 v1 SSTable/MANIFEST/Snapshot，详见 [raftkv_ts_technical_design.md](refine/20261225_raftkv_ts/raftkv_ts_technical_design.md) 与 [raftkv_ts_feature_record.md](refine/20261225_raftkv_ts/raftkv_ts_feature_record.md)）：

- **编码、压缩与 SSTable v2（Phase 0–1）**：大端保序 `TsKeyCodec`、独立 Castagnoli `Crc32c()`/`Crc32cExtend()`、自包含 `MiniLz4`、UB-free `DeltaOfDelta` 与位模式精确 `Gorilla`、列式 `TsBlockBuilder`/`TsBlockReader`（含 `kDeletion`/非 Tick 安全回退）、以及 72B Footer + 5B 压缩头 + 8B Trailer 的 SSTable v2（无缝兼容读取 v1 48B Footer）。
- **MANIFEST v2、剪枝、防复活 TTL、分层与快照扫描（Phase 2）**：`kManifestFormatVersion = 2`（持久化时间/标的/`tier`/`ttl_watermark_ns`，只读 `ValidateDirectory()`，v1 恢复时原子升级）、`Get`/`Scan` Key 范围与单 symbol 时间剪枝、零 `wall_clock` 不动点闭包防幽灵复活 TTL 整表淘汰、冷热分层定向 Compaction 重压缩（`tier=0` 低延迟 `kNone` → `tier=1` `kMiniLz4`/`kTsColumnar`），以及基于 `shared_lock` 快照与 `MergingIterator` `max_sequence` 过滤的无撕裂减锁 `Scan()`。
- **流式 Snapshot v2、基准与回归（Phase 3–4）**：`RFTSNP01` v2（固定 64KB 缓冲流式 `Crc32cExtend` + 可选分块 `MiniLz4` + 单遍 `.tmp` 暂存原子 `rename`，兼容 v1）、纯存储微基准 `ts_storage_bench`（Release `-O3` 下 `v2_columnar` **25.02 B/tick，2.653× vs v1**；窄窗单标的扫描 **`2,512.21 QPS`**、仅读 1/8 文件）、模拟 `FeedHub` 对比测试 `ts_compare_test`（**10.34× vs raw text**）与损坏注入测试 `ts_corruption_test`；**Debug / ASan+UBSan / TSan** 全量 **397/397 测试零警告通过**。

---

### `raft_storage/RaftProxy/` 协议增强、管理面与 `te::net` 接入（`refine/20261225_raftproxy_ext`）

在既有 **C++20 `RaftProxy`** 内部完成 Phase 0–4（`F0.1`–`F4.3`）全部 18 个特性（零改动 `RaftKV`/`RaftPD`/`common/*`、默认 `OFF` 开关安全接入、完整保留既有 `SCAN` 兼容，详见 [raftproxy_ext_technical_design.md](refine/20261225_raftproxy_ext/raftproxy_ext_technical_design.md) 与 [raftproxy_ext_feature_record.md](refine/20261225_raftproxy_ext/raftproxy_ext_feature_record.md)）：

- **零拷贝分帧、`te::net` 双 Loop 与管理面骨架（Phase 0）**：`RespParser` 新增 `std::string_view` 零拷贝解析核心并收紧默认 `max_bulk_string_bytes` 至 `16 MiB`；新增默认 `OFF` 开关 `RAFTPROXY_USE_TE_NET` 与基于 `weak_ptr` + 四步无 UAF 停机顺序的 `TeNetProxyServer`；新增独立开关 `RAFTPROXY_ENABLE_ADMIN_HTTP` 与默认绑定 `127.0.0.1` 的 `AdminHttpServer`（精确区分 `400`/`405`/`404`）。
- **RESP 扩展、顺序屏障 Pipeline 与安全治理（Phase 1）**：扩展 `PING`/`INFO`/`CLIENT LIST` 与游标式 `RSCAN`（保留 4 参数 `SCAN` 不变）；实现严格只读白名单（`GET`/`MGET`/`PING`/`INFO`）+ 条数/字节双上限的 `PipelineDispatcher`；共享层常量时间比对 `AuthGuard`（`MULTI` 态拒绝 `AUTH`）；定长环形缓冲 `SlowLog`、最大连接数与空闲超时踢出。
- **只读快照、管理 API、背压与 `te::coro` 复测（Phase 2）**：导出 `RegionCache`/`KvBackendClient`/`CircuitBreaker`/`LockResolver`/`TsoClient` 线程安全只读快照与原子计数，落地 `/api/v1/{cluster,regions,locks,tso}` 四个纯只读零阻塞端点；完成 `RAFTPROXY_USE_TE_CORO` 优化复测（[te_coro_recheck_report.md](raft_storage/RaftProxy/results/te_coro_recheck_report.md)）与 `OnConnection` 逐连接高水位滞回背压。
- **`KVQL` 只读查询与故障注入（Phase 3）**：`ScatterGather::ExecuteScanEntries` 保留完整 `(key, value)`（明确无 `read_ts` 跨页快照语义与 MVCC 前缀隔离）；O(1) 迭代式非递归 `KvqlParser`（`GET`/`SCAN`/`SELECT ... BETWEEN [start, end)`）与 `KvqlExecutor`（含全 `0xFF` 前缀防回绕与 `NotLeader`/分裂热点压测）；双 Loop 端到端故障注入测试 `te_net_fault_injection_test`（宕机恢复、分裂重试、MVCC 锁冲突解析、骤断 + 四步停机交错）。
- **单变量基准、管理面压测与全矩阵回归（Phase 4）**：产出公平口径单变量基准报告 [te_net_proxy_report.md](raft_storage/RaftProxy/results/te_net_proxy_report.md)（定位 `te::net::TcpConnection` 未开 `TCP_NODELAY` 及生产 `Drain()` 尚未接入 `PipelineDispatcher`；默认建议 `USE_TE_NET=OFF`、`USE_TE_CORO=OFF`、`enable_concurrent_reads=true`）、畸形 HTTP 与并发抓取压测 `admin_http_test`、以及 **14/14 全组合回归**（[phase4_regression_report.md](raft_storage/RaftProxy/results/phase4_regression_report.md)，0 编译警告、0 Sanitizer 报告，并修复 `proxy_config_test` 遗漏 `RAFTPROXY_TSAN_TEST_LAUNCHER`）。

---

## 十一、后续添加新功能 / 新模块应放在哪里

| 需求类型 | 放置位置 | 说明 |
| :--- | :--- | :--- |
| 与业务无关的通用数据结构、并发原语、算法工具 | `common/common_ds/include/common_ds/` | 核心头优先保持 C++17 兼容；仅依赖 C++20 `concepts`/`coroutine` 的部分放到 `common_ds::channels` 或独立 C++20 target |
| 通用的指标采集、日志、追踪、系统工具 | `common/` 下新建子目录（如 `common/<lib>/`） | 同步在根 `CMakeLists.txt` 中注册，禁止反向依赖上层模块 |
| Raft 共识、LSM 存储、调度器、TSO、代理协议、分布式事务相关功能 | `raft_storage/RaftKV/`、`RaftPD/` 或 `RaftProxy/`（新组件建在 `raft_storage/<Module>/`） | `RaftKV`/`RaftPD` 遵循 C++17，`RaftProxy` 遵循 C++20 |
| 撮合、风控、行情、OMS/清算、事件总线、网关、交易运行时相关功能 | `trade_engine/` 下对应子模块（新组件建在 `trade_engine/<Module>/`） | 遵循 C++20；交易域共用类型/协议放在 `trade_engine/trading_common/` |
| 交易引擎对 Raft 存储的新适配逻辑 | 对应交易模块内的 `integration/` 或 `storage/` 目录 | 保持依赖方向 `trade_engine -> raft_storage` |
| 架构设计文档与技术方案 | `docs/` 或 `refine/` | 变更计划/记录继续放在 `AiRecord/` |

---

## 十二、常用构建与测试命令

```bash
# 1. 构建并测试公共数据结构库（同时验证 C++17 与 C++20）
cmake -S common/common_ds -B build/common_ds -G Ninja -DBUILD_TESTING=ON
cmake --build build/common_ds --parallel
ctest --test-dir build/common_ds --output-on-failure

# 2. 构建并测试轻量级 C++20 协程库（te::coro，支持 ASan/UBSan/TSan）
cmake -S common/coro -B build/coro -DCMAKE_BUILD_TYPE=Debug -DTE_CORO_BUILD_TESTS=ON
cmake --build build/coro --parallel
ctest --test-dir build/coro --output-on-failure
# TSan 示例：
# cmake -S common/coro -B build/coro_tsan -DTE_CORO_ENABLE_TSAN=ON -DTE_CORO_BUILD_TESTS=ON

# 3. 构建并测试轻量级 Reactor 网络库（te::net，支持 ASan/UBSan/TSan/C++20）
cmake -S common/net -B build/net -DCMAKE_BUILD_TYPE=Debug -DBUILD_TESTING=ON
cmake --build build/net --parallel
ctest --test-dir build/net --output-on-failure
# TSan 示例（测试命令自动附带 setarch x86_64 -R）：
# cmake -S common/net -B build/net_tsan -DTE_NET_ENABLE_TSAN=ON -DBUILD_TESTING=ON

# 4. 构建并测试分层内存分配器（te::mem，支持 ASan/UBSan/TSan/Release 基准）
cmake -S common/tcmalloc_lite -B build/tcmalloc_lite -DCMAKE_BUILD_TYPE=Debug
cmake --build build/tcmalloc_lite --parallel
ctest --test-dir build/tcmalloc_lite --output-on-failure
# TSan 示例（测试命令自动附带 setarch x86_64 -R）：
# cmake -S common/tcmalloc_lite -B build/tcmalloc_lite_tsan -DTE_TCMALLOC_LITE_ENABLE_TSAN=ON
# Release 基准测试：
# cmake -S common/tcmalloc_lite -B build/tcmalloc_lite_release -DCMAKE_BUILD_TYPE=Release
# cmake --build build/tcmalloc_lite_release --target te_tcmalloc_lite_bench
# ./build/tcmalloc_lite_release/tests/te_tcmalloc_lite_bench

# 5. 构建并测试原生 Linux 异步 I/O 引擎（te::io_uring，支持 ASan/UBSan/TSan/C++20/基准测试）
cmake -S common/io_uring -B build/io_uring -DCMAKE_BUILD_TYPE=Debug -DTE_IO_URING_BUILD_TESTS=ON
cmake --build build/io_uring --parallel
ctest --test-dir build/io_uring --output-on-failure
# Release 基准测试：
# cmake -S common/io_uring -B build/io_uring_release -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_FLAGS_RELEASE="-O3 -DNDEBUG" -DTE_IO_URING_BUILD_TESTS=ON
# cmake --build build/io_uring_release --target te_io_uring_bench
# ./build/io_uring_release/tests/te_io_uring_bench
# 可选 net IoUringPoller 适配器测试：
# cmake -S common/io_uring -B build/io_uring_net -DTE_IO_URING_BUILD_TESTS=ON -DTE_IO_URING_BUILD_NET_ADAPTER_TESTS=ON

# 6. 构建并测试零拷贝 SBE 二进制编解码库（te::sbe，纯 header-only C++20）
cmake -S common/sbe -B build/sbe-debug -DCMAKE_BUILD_TYPE=Debug -DTE_SBE_BUILD_TESTS=ON
cmake --build build/sbe-debug --parallel
ctest --test-dir build/sbe-debug --output-on-failure
# ASan+UBSan 预设与 Release 基准测试：
# cmake -S common/sbe -B build/sbe-asan-ubsan -DCMAKE_BUILD_TYPE=Debug -DTE_SBE_BUILD_TESTS=ON -DTE_SBE_ENABLE_ASAN=ON -DTE_SBE_ENABLE_UBSAN=ON
# cmake -S common/sbe -B build/sbe-release -DCMAKE_BUILD_TYPE=Release -DTE_SBE_BUILD_TESTS=ON
# cmake --build build/sbe-release --target te_sbe_bench --parallel
# ./build/sbe-release/tests/te_sbe_bench

# 7. 构建并测试无锁 Flight Recorder 与链路追踪（te::tracing_core / te::tracing）
cmake -S common/tracing -B build/tracing -DCMAKE_BUILD_TYPE=Debug -DTE_TRACING_BUILD_TESTS=ON
cmake --build build/tracing --parallel
ctest --test-dir build/tracing --output-on-failure
# Release 基准测试（五模式对比）：
# cmake -S common/tracing -B build/tracing_rel -DCMAKE_BUILD_TYPE=Release -DTE_TRACING_BUILD_TESTS=ON
# cmake --build build/tracing_rel --parallel
# ./build/tracing_rel/tests/te_tracing_bench_enabled
# ./build/tracing_rel/tests/te_tracing_bench_disabled

# 8. 构建并测试协程化异步 RPC 框架（te::rpc，支持 Debug/ASan+UBSan/TSan/Release 预设）
cmake -S common/rpc -B build/common_rpc-debug -G Ninja -DCMAKE_BUILD_TYPE=Debug -DTE_RPC_BUILD_TESTS=ON
cmake --build build/common_rpc-debug --parallel
ctest --test-dir build/common_rpc-debug --output-on-failure
# Release 基准测试：
# cmake -S common/rpc -B build/common_rpc-release -G Ninja -DCMAKE_BUILD_TYPE=Release -DTE_RPC_BUILD_TESTS=ON
# cmake --build build/common_rpc-release --target te_rpc_bench --parallel
# ./build/common_rpc-release/tests/te_rpc_bench

# 9. 构建并测试算法交易与智能拆单引擎（algo::engine，支持 debug / asan-ubsan 预设）
cmake -S trade_engine/AlgoEngine -B trade_engine/AlgoEngine/build/debug --preset debug
cmake --build trade_engine/AlgoEngine/build/debug --parallel
ctest --test-dir trade_engine/AlgoEngine/build/debug --output-on-failure
# ASan+UBSan 预设与合成行情基准：
# cmake -S trade_engine/AlgoEngine -B trade_engine/AlgoEngine/build/asan-ubsan --preset asan-ubsan
# cmake --build trade_engine/AlgoEngine/build/asan-ubsan --parallel
# ctest --test-dir trade_engine/AlgoEngine/build/asan-ubsan --output-on-failure
# ./trade_engine/AlgoEngine/build/debug/tests/algo_quality_bench

# 10. 构建并测试事件驱动量化回测引擎（backtest::engine，支持 debug / asan-ubsan 预设）
cmake -S trade_engine/BacktestEngine -B trade_engine/BacktestEngine/build/debug --preset debug
cmake --build trade_engine/BacktestEngine/build/debug --parallel
ctest --test-dir trade_engine/BacktestEngine/build/debug --output-on-failure
# ASan+UBSan、可选 matchcore 交叉校验与 Release -O3 基准测试：
# cmake -S trade_engine/BacktestEngine -B trade_engine/BacktestEngine/build/asan-ubsan --preset asan-ubsan
# cmake --build trade_engine/BacktestEngine/build/asan-ubsan --parallel
# ctest --test-dir trade_engine/BacktestEngine/build/asan-ubsan --output-on-failure
# cmake -S trade_engine/BacktestEngine -B trade_engine/BacktestEngine/build/cross-check -G Ninja -DBUILD_TESTING=ON -DBACKTEST_ENABLE_MATCHCORE_CROSS_CHECK=ON -DCMAKE_TOOLCHAIN_FILE=$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake
# cmake --build trade_engine/BacktestEngine/build/cross-check --target backtest_cross_check_test
# ctest --test-dir trade_engine/BacktestEngine/build/cross-check -R CrossCheck --output-on-failure
# ./trade_engine/BacktestEngine/build/release/tests/backtest_bench

# 11. 构建并测试策略 SDK 与做市引擎（mm::market_maker，支持 debug / asan-ubsan / tsan 预设）
cmake -S trade_engine/MarketMaker -B trade_engine/MarketMaker/build/asan-ubsan --preset asan-ubsan
cmake --build trade_engine/MarketMaker/build/asan-ubsan --parallel
ctest --test-dir trade_engine/MarketMaker/build/asan-ubsan --output-on-failure
./trade_engine/MarketMaker/build/asan-ubsan/tests/mm_param_bench

# 12. 构建并测试保证金与多资产清算引擎（margin::clearing，支持 debug / asan-ubsan / tsan 预设）
cmake -S trade_engine/MarginClearing -B trade_engine/MarginClearing/build/debug --preset debug
cmake --build trade_engine/MarginClearing/build/debug --parallel
ctest --test-dir trade_engine/MarginClearing/build/debug --output-on-failure
# ASan+UBSan、TSan 与 Release -O3 10 万账户 MTM 基准测试：
# cmake -S trade_engine/MarginClearing -B trade_engine/MarginClearing/build/asan-ubsan --preset asan-ubsan
# cmake --build trade_engine/MarginClearing/build/asan-ubsan --parallel
# ctest --test-dir trade_engine/MarginClearing/build/asan-ubsan --output-on-failure
# cmake -S trade_engine/MarginClearing -B trade_engine/MarginClearing/build/tsan --preset tsan
# cmake --build trade_engine/MarginClearing/build/tsan --parallel
# ctest --test-dir trade_engine/MarginClearing/build/tsan --output-on-failure
# ./trade_engine/MarginClearing/build/release-bench/tests/margin_clearing_mtm_bench

# 13. 构建并测试旁路异常交易监控与合规审计引擎（surveillance::engine，支持 debug / asan-ubsan / tsan 预设）
cmake -S trade_engine/Surveillance -B trade_engine/Surveillance/build/debug --preset debug
cmake --build trade_engine/Surveillance/build/debug --parallel
ctest --test-dir trade_engine/Surveillance/build/debug --output-on-failure
# 离线全量重扫 CLI 与 Release -O3 吞吐基准测试：
# ./trade_engine/Surveillance/build/debug/te_surveillance_scan --help
# cmake -S trade_engine/Surveillance -B trade_engine/Surveillance/build/release -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_FLAGS_RELEASE="-O3 -DNDEBUG" -DCMAKE_TOOLCHAIN_FILE=$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake
# cmake --build trade_engine/Surveillance/build/release --target surveillance_bench --parallel
# ./trade_engine/Surveillance/build/release/tests/surveillance_bench

# 14. 使用根 preset 构建并测试交易引擎（bridge 集成）
cmake --preset debug
cmake --build --preset debug --parallel
ctest --preset debug

# 15. 在根构建中按需开启公共基础库开关（默认均为 OFF，不影响既有构建）
#    -DBUILD_NET=ON                    -> 注册 te::net (common/net)
#    -DBUILD_CORO=ON                   -> 注册 te::coro (common/coro)
#    -DBUILD_TCMALLOC_LITE=ON          -> 注册 te::tcmalloc_lite（命名空间 te::mem，common/tcmalloc_lite）
#    -DGATEWAY_USE_TE_NET=ON           -> 订单/行情网关切换至 te::net 后端（需配合 BUILD_GATEWAY=ON）
#    -DMATCHCORE_ENABLE_TCMALLOC_LITE=ON -> 启用 MatchEngine 的 TcMallocOrderNodeAllocator 适配器
#    -DRAFTPROXY_USE_TE_CORO=ON        -> RaftProxy 独立构建时切换至 te::coro 协程栈
#    使用根 asan/tsan preset 时，请由 preset 统一传递 sanitizer 参数，保持 TE_*_ENABLE_* 为 OFF，避免选项冲突。
cmake --preset debug -B build/with_common \
  -DBUILD_NET=ON -DBUILD_CORO=ON -DBUILD_TCMALLOC_LITE=ON
cmake --build build/with_common --target te_net te_coro te_tcmalloc_lite --parallel

# 16. 构建并测试 RaftKV（含时序存储与压缩增强 raftkv_ts，支持 ENABLE_ASAN / ENABLE_TSAN）
cmake -S raft_storage/RaftKV -B build/raftkv-dev -G Ninja -DCMAKE_BUILD_TYPE=Debug
cmake --build build/raftkv-dev --parallel
ctest --test-dir build/raftkv-dev --output-on-failure
# Release -O3 纯存储微基准：
# cmake -S raft_storage/RaftKV -B build/raftkv-release -G Ninja -DCMAKE_BUILD_TYPE=Release
# cmake --build build/raftkv-release --target ts_storage_bench
# ./build/raftkv-release/ts_storage_bench

# 17. 构建并测试 RaftProxy（含可选 RAFTPROXY_USE_TE_NET / RAFTPROXY_USE_TE_CORO / RAFTPROXY_ENABLE_ADMIN_HTTP，均默认 OFF）
cmake -S raft_storage/RaftProxy -B build/raftproxy-dev -G Ninja -DCMAKE_BUILD_TYPE=Debug \
  -DRAFTPROXY_ENABLE_FULL_CLUSTER_TEST=OFF
cmake --build build/raftproxy-dev --parallel
ctest --test-dir build/raftproxy-dev --output-on-failure
# 全开关 + TSan 联调示例：
# cmake -S raft_storage/RaftProxy -B build/raftproxy-all-tsan -DCMAKE_BUILD_TYPE=Debug \
#   -DENABLE_TSAN=ON -DRAFTPROXY_USE_TE_NET=ON -DRAFTPROXY_USE_TE_CORO=ON \
#   -DRAFTPROXY_ENABLE_ADMIN_HTTP=ON -DRAFTPROXY_ENABLE_FULL_CLUSTER_TEST=OFF
# cmake --build build/raftproxy-all-tsan --parallel
# ctest --test-dir build/raftproxy-all-tsan --output-on-failure
```

各子模块也可直接指定 `-S <layer>/<module>` 独立配置和运行其单元测试（如 `-S raft_storage/RaftKV`、`-S trade_engine/MatchEngine` 等）。
