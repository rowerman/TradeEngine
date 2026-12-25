# 异步 I/O 引擎（io_uring）技术设计文档（Rev 2）

## 1. 项目概述与设计目标

本项目旨在构建一个 **零外部依赖、纯原生 Linux syscall + `mmap`** 的轻量级异步 I/O 引擎（目录 `common/io_uring/`，命名空间 `te::io_uring`，CMake target `te::io_uring`），为异步网络与顺序 WAL 落盘提供统一的 Linux `io_uring` 提交/收割抽象。

> **环境与路线决策**：当前宿主机内核为 Linux `6.8.0-155-generic`，且未安装 `liburing-dev`。按仓库 `common/net`、`common/tcmalloc_lite` 的零外部依赖原则，本模块直接基于 `<linux/io_uring.h>` UAPI 结构体 + `syscall(__NR_io_uring_setup / __NR_io_uring_enter / __NR_io_uring_register)` + `mmap` 实现，**不依赖 `liburing`、Boost 或任何第三方库**。

### 1.1 C++ 标准与构建兼容性决策

- 核心 target `te_io_uring`（`STATIC`，alias `te::io_uring`）采用 **`target_compile_features(te_io_uring PUBLIC cxx_std_17)`**，确保同时兼容 C++17 模块（`common/net`、`RaftKV`）与 C++20 模块（`trade_engine/*`、`common/coro`）。
- 严格开启 `-Wall -Wextra -Wpedantic -Werror`（`PRIVATE`）。
- 提供独立开关 `TE_IO_URING_BUILD_TESTS`、`TE_IO_URING_ENABLE_ASAN`、`TE_IO_URING_ENABLE_UBSAN`、`TE_IO_URING_ENABLE_TSAN`（TSan 附带 `setarch x86_64 -R`，且 GCC 13 `-Werror` 下为 `PRIVATE` 添加 `-Wno-tsan` 防止 `std::atomic_thread_fence` 触发 `-Werror=tsan`）。本次文档阶段不修改根 `CMakeLists.txt` 与 `common/net`。

### 1.2 核心设计目标

- **零外部依赖、零反向业务耦合**：不 `#include` 任何 `trade_engine/*`、`raft_storage/*`、`common/coro/*`、`common/tcmalloc_lite/*` 头文件；公共头不泄露裸 `<linux/io_uring.h>` 类型，定义自有 `Opcode` / `SetupFlag` / `PollEvent` 枚举常量。
- **单环单线程所有权**：`IoUring` 实例遵循单线程提交/收割（`SQ` / `CQ` 非锁竞争快路径）；开启 `enable_single_issuer` 时环严格绑定创建线程（除非配合 `IORING_SETUP_R_DISABLED` 延迟激活）。
- **C++17 合法的原子内存序与内核 ABI 安全**：严禁对 `mmap` 裸 `uint32_t*` 强转 `std::atomic<uint32_t>*` 或调用 C++17 不接受裸指针的 `std::atomic_load_explicit`；统一使用 `__atomic_load_n` / `__atomic_store_n` 并附 `static_assert(std::atomic<std::uint32_t>::is_always_lock_free)`（C++20 内部可选 `std::atomic_ref`）。
- **严格资源生命期**：所有内核注册资源（`FixedBuffers`、`FixedFiles`、`ProvidedBufferRing`）与 `IoUring` 通过 `std::weak_ptr`/代次句柄或内部所有权绑定，确保**先取消/完成在途请求 → 再 `UNREGISTER` → 再 `munmap` / `close`**。

---

## 2. 整体分层架构

```text
+-------------------------------------------------------------------+
| 上层调用方 / 可选适配器（单向依赖 te::io_uring）                      |
| - IoUringPoller（需先在 common/net 增加可选 Poller 注入缝隙，见 §3.3）|
| - AsyncWalWriter 示例（批量 Write + 短写校验 + Link Fdatasync）      |
+-------------------------------------------------------------------+
                |  Submit() / SubmitAndWait() / PeekBatchCqe()
                v
+-------------------------------------------------------------------+
| [Layer 3] 内核注册资源（受 RingLifetime 守卫约束）                   |
| - FixedBuffers（IORING_REGISTER_BUFFERS + 槽位在途引用计数）        |
| - FixedFiles（稀疏槽位初值 -1；UPDATE 跳过用 IORING_REGISTER_FILES_SKIP = -2） |
| - ProvidedBufferRing（2 的幂页对齐环 + __ATOMIC_RELEASE tail 更新） |
| - MsgRingNotifier（跨环 IORING_OP_MSG_RING 唤醒）                   |
+-------------------------------------------------------------------+
                |  PrepRead / PrepWrite / PrepAccept / PrepPollAdd ...
                v
+-------------------------------------------------------------------+
| [Layer 2] 核心 IoUring 引擎与 SQE/CQE 抽象                          |
| - IoUring（Create/参数互斥校验/mmap/submit/wait/register/probe）     |
| - SqeBuilder（清零填充、IOSQE_IO_LINK、user_data 安全编码）          |
| - CqeView（res/flags/HasMore/HasBuffer/BufferId/Advance）           |
| - CapabilityProbe（IORING_REGISTER_PROBE 探测自有 Opcode 枚举）     |
+-------------------------------------------------------------------+
                |  syscall(__NR_io_uring_*) + mmap
                v
+-------------------------------------------------------------------+
| [Layer 1] Linux UAPI 与无锁环形指针原语                              |
| - sys_uring.h（syscall 号兼容、io_uring_params 校验、errno 映射）    |
| - RingPointers（__atomic_load_n / __atomic_store_n 封装）           |
| - Status / StatusOr / Opcode / SetupFeatures（纯 C++17 公共头）     |
+-------------------------------------------------------------------+
```

---

## 3. 对外暴露接口与解耦边界

### 3.1 禁止事项

- **禁止**在 `common/io_uring/` 核心库中 `#include` 任何 `trade_engine/*`、`raft_storage/*`、`common/coro/*`、`common/net/*` 头文件。
- **禁止**假设所有内核都支持 6.x 新特性（如 `IORING_ACCEPT_MULTISHOT`、`IORING_RECV_MULTISHOT`、`IORING_OP_MSG_RING`、`IORING_REGISTER_PBUF_RING`）；必须经 `CapabilityProbe` 运行期探测。
- **禁止**在文档或代码中引用不存在的 opcode——注意 Linux UAPI 中**不存在** `IORING_OP_POLL_MULTISHOT`，多发 poll 的正确写法是 **`IORING_OP_POLL_ADD` 搭配 `sqe->len |= IORING_POLL_ADD_MULTI`**。

### 3.2 最小核心 API 轮廓（`namespace te::io_uring`，纯 C++17）

```cpp
enum class Opcode : std::uint8_t {
  kNop = 0,
  kReadv,
  kWritev,
  kFsync,
  kReadFixed,
  kWriteFixed,
  kPollAdd,
  kPollRemove,
  kTimeout,
  kTimeoutRemove,
  kAccept,
  kAsyncCancel,
  kLinkTimeout,
  kConnect,
  kClose,
  kRead,
  kWrite,
  kSend,
  kRecv,
  kMsgRing,
  // 内部经显式映射函数/查表转换到真实 <linux/io_uring.h> IORING_OP_*（勿直接 static_cast！）
};

struct RingOptions {
  std::uint32_t entries = 256;
  std::uint32_t cq_entries = 0;         // 0 表示默认 2 * entries
  bool enable_sqpoll = false;
  std::uint32_t sq_thread_idle_ms = 20;
  std::int32_t sq_thread_cpu = -1;      // >= 0 时自动置位 IORING_SETUP_SQ_AFF
  bool enable_single_issuer = false;    // 绑定创建线程（配合 R_DISABLED 可移交）
  bool enable_coop_taskrun = false;     // 与 enable_sqpoll 互斥！Create() 校验拒错
};

class IoUring {
 public:
  static StatusOr<std::unique_ptr<IoUring>> Create(const RingOptions& opts);
  ~IoUring() noexcept;

  bool SupportsOpcode(Opcode op) const noexcept;
  bool SupportsFeature(std::uint32_t feature_bit) const noexcept;

  Sqe* GetSqe() noexcept;  // SQ 满时返回 nullptr
  StatusOr<int> Submit() noexcept;
  // timeout 内部转换为 CLOCK_MONOTONIC 绝对 deadline，EINTR 重试不重置预算
  StatusOr<int> SubmitAndWait(std::uint32_t wait_nr,
                              std::chrono::nanoseconds timeout = std::chrono::nanoseconds{-1}) noexcept;

  // 纯 C++17 接口：指针 + 容量（不使用 C++20 std::span）
  std::size_t PeekBatchCqe(CqeView* out, std::size_t max_count) noexcept;
  void CqAdvance(std::size_t count) noexcept;

  int ring_fd() const noexcept;
};
```

### 3.3 与 `common/net` 对接契约（补齐 `net F5.5`）

经核对 `common/net/src/event_loop.cc` 与 `poller.cc`：当前 `EventLoop` 构造器写死 `poller_(Poller::NewDefaultPoller(this))`，`Poller::NewDefaultPoller` 仅支持 `EPollPoller`/`PollPoller`，**没有外部 Poller 注入缝隙**。因此：
- 在后续独立集成 PR 中，先为 `common/net::EventLoop` 添加最小注入缝隙（如工厂钩子或 `PollerCreator` 构造参数，默认行为零变化）。
- `IoUringPoller` 实现契约：
  - 使用 **`slot_index | (generation << 32)`** 编码 `user_data`（**严禁**放裸 `Channel*`）；`RemoveChannel()` 递增代次并丢弃滞留 CQE，彻底消除 UAF。
  - 对齐 `EPollPoller` 的 level-triggered 语义：采用 one-shot `IORING_OP_POLL_ADD` 并在触发后由 `UpdateChannel` 或事件循环重新挂起（避免多发 poll 滞留竞态）；明确 `timeout_ms == 0`（非阻塞 `PeekBatchCqe`）与 `timeout_ms == -1` 映射，兼容 `EventLoop::LoopOnce(0)`。

---

## 4. 关键机制与并发/生命期不变量

- **单一映射、`NODROP` 与 `dropped`/`overflow` 语义**：检查 `params.features & IORING_FEAT_SINGLE_MMAP`（共享 `sq_ptr == cq_ptr` 仅 `munmap` 一次）；检查 `IORING_FEAT_NODROP`；暴露统计指标 `sq.dropped` 与 `cq.overflow`，当 `IORING_SQ_CQ_OVERFLOW` 置位时触发 `io_uring_enter(..., IORING_ENTER_GETEVENTS)` 冲刷。
- **SQ/CQ 内存序与 `SQPOLL` 全屏障（防丢唤醒死锁）**：
  - 提交：`__atomic_store_n(&sq.array[tail & mask], sq_idx, __ATOMIC_RELAXED)` → `__atomic_store_n(sq.tail, tail + n, __ATOMIC_RELEASE)`；读取 `sq.head` 用 `__ATOMIC_ACQUIRE`。
  - **`SQPOLL` 唤醒铁律**：`__atomic_store_n(sq.tail, ..., __ATOMIC_RELEASE)` → **`std::atomic_thread_fence(std::memory_order_seq_cst)`** → `__atomic_load_n(sq.flags, __ATOMIC_RELAXED)`；仅 `IORING_SQ_NEED_WAKEUP` 置位时调用 `io_uring_enter(..., IORING_ENTER_SQ_WAKEUP)`。缺 `seq_cst` 栅栏在 x86-64 Store-Load 重排下会永久挂起！
  - 收割：`__atomic_load_n(cq.tail, __ATOMIC_ACQUIRE)` → 消费完 `cqe` 后 `__atomic_store_n(cq.head, ..., __ATOMIC_RELEASE)`。
- **参数互斥校验**：`Create()` 前显式拒绝 `enable_sqpoll && enable_coop_taskrun` 以及 **`sq_thread_cpu >= 0 && !enable_sqpoll`**（内核均直接返回 `-EINVAL`）；`sq_thread_cpu >= 0 && enable_sqpoll` 自动置位 `IORING_SETUP_SQ_AFF`；文档明确 `enable_single_issuer` 的创建线程绑定规则。
- **`SubmitAndWait` 超时与 `EINTR`**：优先探测 `IORING_FEAT_EXT_ARG` 使用 `struct io_uring_getevents_arg` 携带超时；若内核不支持该特性，则回退前预留专用 SQ 槽与 sentinel `user_data` 下发 `PrepTimeout`（用户请求先完成时负责取消残留 timeout 并吞掉 sentinel CQE）。相对超时在循环前统一转为 `CLOCK_MONOTONIC` 绝对 deadline，避免 `EINTR` 重试重置预算。
- **内核注册资源生命期**：
  - `FixedBuffers` / `FixedFiles` / `ProvidedBufferRing` 内部持有 `RingLifetimeGuard`（`std::weak_ptr<RingToken>` + `inflight_count`）。若 `IoUring` 已关闭则跳过 `UNREGISTER` 防止操作复用 fd；在途槽位未归零前严禁释放/注销缓冲内存。
  - `FixedFiles` 稀疏初始化槽位必须填入 `-1`（`IORING_REGISTER_FILES` 传 `-2` 会返回 `-EBADF`）；`IORING_REGISTER_FILES_SKIP`（`-2`）仅用于 `IORING_REGISTER_FILES_UPDATE` 表示保持现有槽位不变；使用 `IORING_OP_CLOSE` 关闭 direct descriptor 时须设 `sqe->file_index = slot_index + 1`（**不是** `IOSQE_FIXED_FILE`）。
  - `ProvidedBufferRing`：`ring_entries` 须为 2 的幂（≤ 32768）且页对齐（或使用 `IOU_PBUF_RING_MMAP`）；归还缓冲写入 `addr`/`len`/`bid` 后必须对 `br->tail` 执行 `__ATOMIC_RELEASE` 存储；SQE 须置 `IOSQE_BUFFER_SELECT` 与 `buf_group`；从 `cqe->flags >> 16`（检查 `IORING_CQE_F_BUFFER`）提取 `bid`；遇 `-ENOBUFS` 时多发 recv 会清掉 `IORING_CQE_F_MORE`，须补环后重挂。
- **取消与短写语义**：`IORING_OP_ASYNC_CANCEL` 支持 `IORING_ASYNC_CANCEL_ALL` / `_FD`，视 `-ENOENT`/`-EALREADY` 为正常竞态完成；被取消请求在原 CQE 返回前仍被内核持有，**严禁**提前释放缓冲区。在 Linux `6.8` 实测中，`IOSQE_IO_LINK` 在短读/短写（`0 < res < expected`）及 `< 0` 错误时均会以 `-ECANCELED` 取消后续 linked SQE（而 `IOSQE_IO_HARDLINK` 会继续执行后续请求）；无论使用何种链接标志，调用方都须显式校验 `cqe.res()` 并循环补写剩余字节。

---

## 5. 性能基准与验证策略

- **单元测试**：覆盖基础 `NOP`、文件读写与短写补写、链式 `IOSQE_IO_LINK`、绝对超时与取消竞态、`FixedBuffers`、`FixedFiles`（稀疏槽+direct close）、TCP 收发、`MultishotAccept`/`POLL_ADD + IORING_POLL_ADD_MULTI`、`ProvidedBufferRing`（含 `-ENOBUFS` 耗尽恢复）、`MSG_RING` 跨环唤醒、以及 `SQ` 满/`CQ` 溢出与析构乱序守卫。
- **基准测试**：Release `-O3` 对比 `EPollPoller` vs `IoUringPoller`（1/4 线程，256B/4KB）与同步 `write+fdatasync` vs `io_uring` 批量 `Write + Link Fdatasync`。
