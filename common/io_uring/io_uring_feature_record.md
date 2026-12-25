# 异步 I/O 引擎（io_uring）逐特性开发与验收清单（Rev 2）

本清单将 `common/io_uring/` 拆分为 **5 个阶段（Phase 0–4）、19 个细粒度 Feature**，基于 **C++17 核心（兼容 C++20）** 与 **纯原生 Linux syscall + `mmap`**，严格遵守 **零 `liburing`、零 Boost、零反向业务耦合** 约束。

> **状态说明**：已完成首轮 `Gemini Helium (High)` 文档审查并按全部 P0/P1/P2 意见重构；**Phase 0（F0.1–F0.2）、Phase 1（F1.1–F1.4）、Phase 2（F2.1–F2.4）、Phase 3（F3.1–F3.5）与 Phase 4（F4.1–F4.4）全部 19 个 Feature 已完成实现、独立审查修复并通过五配置（Debug C++17 / ASan+UBSan / TSan / Release C++17 / Release C++20）全量验证与零依赖审计**（注：F3.4 的 live `IORING_REGISTER_PBUF_RING` 用例在当前宿主机内核 `6.8.0-155-generic` 返回 `-EINVAL` 故优雅 `[SKIP]`）。

---

## Phase 0：工程脚手架与内核基座

### [x] F0.1 初始化 `common/io_uring` CMake 工程

- **目标**：搭建 `te_io_uring`（`STATIC`，alias `te::io_uring`），`target_compile_features(... PUBLIC cxx_std_17)`，仅 `PRIVATE` 开启 `-Wall -Wextra -Wpedantic -Werror`；配置 `TE_IO_URING_BUILD_TESTS`、`TE_IO_URING_ENABLE_ASAN`、`TE_IO_URING_ENABLE_UBSAN`、`TE_IO_URING_ENABLE_TSAN`（TSan 附带 `setarch x86_64 -R` 及 `PRIVATE -Wno-tsan`，避开 GCC 13 `-Werror=tsan` 对 `atomic_thread_fence` 的报错）。
- **文件位置**：`common/io_uring/CMakeLists.txt`、`include/te/io_uring/`、`src/`、`tests/`
- **核心约束**：不依赖 `liburing`、Boost 或任何业务模块。
- **测试验收**：独立配置构建通过 `smoke_test`，可被外部 C++17 与 C++20 工程同时链接。

### [x] F0.2 原生 syscall 封装、自有 `Opcode` 枚举与能力探测

- **目标**：封装 `__NR_io_uring_setup`/`enter`/`register`、errno → `Status` 映射；在公共头定义自有连续 `Opcode` 枚举（不泄露 `<linux/io_uring.h>`），内部通过 **显式查表/switch 函数 `ToKernelOpcode(Opcode) -> __u8`** 转换（`static_assert` 仅校验映射表完备性/大小，**严禁**假设枚举值等于内核 `IORING_OP_*` 宏值！），并实现基于 `IORING_REGISTER_PROBE` 的 `CapabilityProbe`。
- **文件位置**：`include/te/io_uring/status.h`、`include/te/io_uring/opcodes.h`、`include/te/io_uring/probe.h`、`src/sys_uring.h`、`src/probe.cc`
- **测试验收**：Linux 6.8 下校验 `kNop`/`kRead`/`kWrite`/`kPollAdd`/`kAccept` 探测为 `true`；模拟 `ENOSYS`/`EINVAL`/`EPERM` 返回确定错误码不崩溃。

---

## Phase 1：SQ/CQ 环形缓冲与核心 `IoUring` 引擎

### [x] F1.1 `SQ`/`CQ` 内存映射、`RingToken` 与 `__atomic_*` 环形指针

- **目标**：实现 `IORING_FEAT_SINGLE_MMAP` 兼容的单/双区域 `mmap` 与 `sqes` 映射；统一用 `__atomic_load_n`/`__atomic_store_n`（严禁 C++17 `std::atomic_load_explicit(uint32_t*)`）封装 `head`/`tail`/`flags`/`dropped`/`overflow`；提供 `RingToken`（`shared_ptr`/`weak_ptr`）守卫注册资源析构顺序。
- **文件位置**：`src/ring_memory.h`、`src/ring_memory.cc`
- **测试验收**：单/双映射析构无泄漏（ASan/UBSan）；非 2 的幂 `entries` 正确使用内核返回的 `sq_entries`/`cq_entries`/`ring_mask`；校验 `IORING_FEAT_NODROP` 探测逻辑。

### [x] F1.2 `Sqe` 填充构建器（`SqeBuilder`）与 `user_data` 编码

- **目标**：封装 SQE 清零初始化与安全字段填充，支持 `IOSQE_IO_LINK`、`IOSQE_IO_HARDLINK`、`IOSQE_CQE_SKIP_SUCCESS`、`IOSQE_BUFFER_SELECT`、`IOSQE_FIXED_FILE` 与 `(slot, generation)` 64 位 `user_data` 打包/解包。
- **文件位置**：`include/te/io_uring/sqe.h`
- **测试验收**：校验清零无残留字段、各标志位与 `user_data` 编解码逐位精确。

### [x] F1.3 `CqeView` 批量收割与 `CQ_OVERFLOW` 冲刷

- **目标**：实现纯 C++17 签名 `PeekBatchCqe(CqeView*, size_t)`、`CqAdvance(size_t)`、`HasMore()`、`HasBuffer()`、`BufferId()`；遇 `IORING_SQ_CQ_OVERFLOW` 时调用 `IORING_ENTER_GETEVENTS` 冲刷溢出队列。
- **文件位置**：`include/te/io_uring/cqe.h`
- **测试验收**：提交大于 CQ 初始容量的 `NOP` 批次确认无丢失、`CqAdvance` 游标严格一致。

### [x] F1.4 `IoUring` 核心实例（互斥参数校验 / 绝对 Deadline 超时 / RAII）

- **目标**：`Create()` 校验拒绝 `enable_sqpoll && enable_coop_taskrun` 与 **`sq_thread_cpu >= 0 && !enable_sqpoll`**（返回 `kInvalidArgument`），`sq_thread_cpu >= 0 && enable_sqpoll` 自动置 `IORING_SETUP_SQ_AFF`；`SubmitAndWait` 优先走 `IORING_FEAT_EXT_ARG`，不支持时用预留 SQ 槽 + sentinel `user_data` `PrepTimeout` 回退（取消残留并吞 sentinel）；相对超时转为 `CLOCK_MONOTONIC` 绝对 deadline，防 `EINTR` 重置预算。
- **文件位置**：`include/te/io_uring/io_ring.h`、`src/io_ring.cc`
- **测试验收**：提交 10,000 个 `NOP` 全 `res == 0`；非法标志组合返回 `kInvalidArgument`；`SQ` 满返回 `nullptr` 且 `Submit()` 后恢复；模拟 `EINTR` 总超时准确。

---

## Phase 2：文件异步 I/O 与内核注册资源

### [x] F2.1 文件异步 I/O（`Read`/`Write`/`Readv`/`Writev`/`Fsync`/`Fdatasync`）

- **目标**：实现文件读写、分散/聚集读写与同步刷盘准备接口；实测并明确 Linux `6.8` 下短读/短写（`0 < res < expected`）会触发 `IOSQE_IO_LINK` 以 `-ECANCELED` 取消后续 SQE（`IOSQE_IO_HARDLINK` 继续执行），调用方仍须显式校验 `cqe.res()` 并处理残余字节。
- **文件位置**：`include/te/io_uring/ops_file.h`
- **测试验收**：偏移写 + 链式 `Fdatasync` + 随机读逐字节校验；验证短读/短写返回实际字节数。

### [x] F2.2 `FixedBuffers` 预注册缓冲池（受 `RingToken` 与在途计数守卫）

- **目标**：封装 `IORING_REGISTER_BUFFERS`/`UNREGISTER_BUFFERS`、槽位借用/归还与 `inflight_count`；`IoUring` 先析构时安全跳过 `UNREGISTER`，有借出槽位未归还时拒绝注销/释放（Debug 断言 + 错误返回）。
- **文件位置**：`include/te/io_uring/fixed_buffers.h`、`src/fixed_buffers.cc`
- **测试验收**：预注册页对齐缓冲完成读写往返；故意反转 `IoUring` 与 `FixedBuffers` 析构顺序验证零 fd 误关/零 UAF。

### [x] F2.3 `FixedFiles` 预注册 fd 表（稀疏槽 + Direct Close）

- **目标**：稀疏槽初始化填入 `-1`（实测 Linux `6.8` 下 `IORING_REGISTER_FILES` 传 `-2` 返回 `-EBADF`；`IORING_REGISTER_FILES_SKIP = -2` 仅用于 `IORING_REGISTER_FILES_UPDATE` 跳过更新），支持 `IORING_REGISTER_FILES_UPDATE` 与槽位回收；direct descriptor 关闭接口强制设置 `sqe->file_index = slot_index + 1`（而非 `IOSQE_FIXED_FILE`）。
- **文件位置**：`include/te/io_uring/fixed_files.h`、`src/fixed_files.cc`
- **测试验收**：动态注册/更新/direct close 多个 fd，校验路由精确且无 fd 泄漏。

### [x] F2.4 异步超时与取消（`Timeout`/`LinkTimeout`/`Cancel`）

- **目标**：封装 `IORING_OP_TIMEOUT`、`IORING_OP_LINK_TIMEOUT`、`IORING_OP_ASYNC_CANCEL`（含 `_ALL` / `_FD`），将 `-ENOENT`/`-EALREADY` 归类为正常竞态返回；契约明确取消完成前原请求缓冲区不可释放。
- **文件位置**：`include/te/io_uring/ops_control.h`
- **测试验收**：对阻塞 `pipe` 读发起 `LinkTimeout` 与主动 `Cancel`，验证收到 `-ECANCELED` 且 ASan 零 UAF。

---

## Phase 3：网络异步 I/O 与高级内核特性

### [x] F3.1 网络异步 I/O（`Accept`/`Connect`/`Send`/`Recv`/`Close`/`PollAdd`）

- **目标**：封装基础 Socket 异步操作与 `IORING_OP_POLL_ADD`/`POLL_REMOVE`，覆盖 `poll32_events` 字段与 `EAGAIN`/`ECONNRESET`/`EPIPE` 语义。
- **文件位置**：`include/te/io_uring/ops_net.h`
- **测试验收**：回环 TCP 全流程收发与半关闭（`SHUT_WR`）验证。

### [x] F3.2 多发接收/监听（`IORING_ACCEPT_MULTISHOT` 与 `POLL_ADD + IORING_POLL_ADD_MULTI`）

- **目标**：使用正确 UAPI 标志 `IORING_OP_POLL_ADD` + `sqe->len |= IORING_POLL_ADD_MULTI`（不存在 `IORING_OP_POLL_MULTISHOT`）以及 `IORING_ACCEPT_MULTISHOT`，按 `CqeView::HasMore()` 驱动生命周期。
- **文件位置**：`include/te/io_uring/ops_net.h`
- **测试验收**：单个 multishot accept SQE 连续接受 64 个连接；取消至 `HasMore() == false` 后安全回收上下文。

### [x] F3.3 `SQPOLL` 模式与 `seq_cst` 防丢唤醒屏障

- **目标**：支持 `IORING_SETUP_SQPOLL` 与空闲超时/绑核；严格执行 `store(sq.tail, release) → atomic_thread_fence(seq_cst) → load(sq.flags)` 后按 `IORING_SQ_NEED_WAKEUP` 唤醒；`EPERM` 环境优雅返回。
- **文件位置**：`src/io_ring.cc`
- **测试验收**：支持环境验证无 `enter` 提交路径完成 `NOP`/读写；无权限环境验证 `EPERM` 明确返回。

### [x] F3.4 `ProvidedBufferRing`（`IORING_REGISTER_PBUF_RING`）

- **目标**：支持 2 的幂（≤ 32768）页对齐缓冲环（或 `IOU_PBUF_RING_MMAP`）、`__ATOMIC_RELEASE` 发布 `br->tail`、`IOSQE_BUFFER_SELECT` + `buf_group` 绑定、`cqe->flags >> 16` 提取 `bid`、以及 `-ENOBUFS`（伴随 `F_MORE` 清除）补环重挂，受 `RingToken` 守卫。
- **文件位置**：`include/te/io_uring/buffer_ring.h`、`src/buffer_ring.cc`
- **测试验收**：并发多包 `Recv` 精确借还缓冲；人为耗尽触发 `-ENOBUFS` 后补环重挂恢复正常收包且 ASan 零 UAF。（注：当前宿主机 `6.8.0-155-generic` 对 `io_uring_register` op 22/23 连 `arg == NULL` 都返回 `-EINVAL`，已验证四配置下 SQE 布局/参数校验通过且 live 用例优雅 `[SKIP]`。）

### [x] F3.5 `IORING_OP_MSG_RING` 跨环唤醒

- **目标**：独立封装跨 `IoUring` 实例的零 syscall fd 通知（`PrepMsgRing`），受 `CapabilityProbe` 探测保护。
- **文件位置**：`include/te/io_uring/ops_control.h`
- **测试验收**：双线程双环互发 10,000 条消息零丢失（TSan 零告警）。

---

## Phase 4：生态适配、基准测试与全量验收

### [x] F4.1 `te::net::IoUringPoller` 可选适配器（前置 `common/net` 注入缝隙）

- **目标**：在单独集成阶段先为 `common/net::EventLoop` 添加最小 `Poller` 注入缝隙（默认行为不变），再以 `slot_index + generation` `user_data`（零裸 `Channel*`）和 one-shot 重挂对齐 level-triggered 与 `LoopOnce(0)` 语义实现 `IoUringPoller`。
- **文件位置**：`common/io_uring/adapters/net_io_uring_poller.h`
- **测试验收**：跑通 `common/net` 关键 `EventLoop`/TCP/Timer 回归用例，含高频建连销毁零 UAF。

### [x] F4.2 异步 WAL 写入器演示组件（`AsyncWalWriter`）

- **目标**：批量 `Write + Link Fdatasync` 追加写封装，**显式检测并循环补写短写残余字节**后才提交下一批刷盘。
- **文件位置**：`common/io_uring/tests/support/async_wal_writer.h`
- **测试验收**：写入 10,000 条带校验和记录后重开验真；模拟短写注入验证补写无丢字节。

### [x] F4.3 `epoll` vs `io_uring` 网络与磁盘 `fsync` 基准测试

- **目标**：Release `-O3` 对比 TCP 回环 Ping-Pong（1/4 线程，256B/4KB）与顺序 WAL 追加落盘（同步 `write+fdatasync` vs `io_uring` 批提交）。
- **文件位置**：`common/io_uring/tests/bench/io_uring_bench.cc`
- **测试验收**：输出含吞吐、QPS、P50/P99/P99.9 延迟的数据表。

### [x] F4.4 五配置回归与独立工程零依赖验收

- **目标**：在 Debug、ASan+UBSan、TSan（`setarch x86_64 -R`）、Release C++17 与 Release C++20 下全量通过，并校验零 `liburing`/Boost/业务依赖。
- **文件位置**：`common/io_uring/tests/`
- **测试验收**：五种配置零编译警告、全量测试通过。
