# 无栈协程库（coro）技术设计文档

## 1. 项目概述与设计目标

本项目旨在构建一个轻量级、零业务耦合的 **无栈协程库（Stackless Coroutine Library）**（下文简称 **`coro`**，命名空间 `te::coro`），聚焦协程生命周期、调度器抽象、结构化并发（`AsyncScope`/`WhenAll`）与异步同步原语设计。

> **与仓库既有代码的边界说明**：`raft_storage/RaftProxy/include/raftproxy/coro/` 已有一套耦合 `raftkv::EventLoop` 的早期协程实现（`Task`、`WhenAll`、`AsyncEvent`、`AsyncSleep`）。`common/coro/` 作为完全解耦、并发安全的通用基础库建设，待稳定后可由 `RaftProxy` 侧通过薄适配器按需迁移/替换（参考 `common/common_ds` 的统一模式）。

### 1.1 C++ 标准与构建兼容性决策

原生无栈协程（`co_await` / `co_yield` / `co_return`、`<coroutine>`、`std::coroutine_handle`）是 **C++20** 语言特性：

- `common/coro/` 使用 **`target_compile_features(te_coro PUBLIC cxx_std_20)`**（不强制覆写全局 `CMAKE_CXX_STANDARD`），`-Werror` 仅设为 `PRIVATE`。
- CMake target 采用 **`te::coro_headers`（`INTERFACE`）+ `te::coro`（`STATIC`，含 `thread_pool_executor.cc`）** 或纯 `STATIC` target，边界清晰。
- **不修改**其他 C++17 模块（`common/net`、`common/tcmalloc_lite`、`RaftKV`、`RaftPD`）的编译标准。

### 1.2 核心设计目标与参考项目

- **零外部依赖、零业务耦合**：绝不引用 `common/net`、`common/tcmalloc_lite`、`trading_common`、`raft_storage/*` 或 `trade_engine/*`。
- **对称转移 + Debug/ASan Trampoline 保障**：针对 **GCC 13.3.0 在 `-O0`/ASan 下抑制尾调用优化**的已知问题（`RaftProxy` 已实测踩坑），支持 `thread_local` trampoline 队列兜底。
- **结构化并发与防丢失唤醒**：补齐非阻塞顶层启动器 `AsyncScope`（`EventLoop` 服务端刚需）、单写者防重入 `FromCallback`、以及完整的 `std::stop_callback` 取消生命周期保障。
- 参考：[lewissbaker/cppcoro](https://github.com/lewissbaker/cppcoro)、[alibaba/async_simple](https://github.com/alibaba/async_simple)、[NNet/coroio](https://github.com/NNet/coroio)。

---

## 2. 整体分层架构

```text
+-------------------------------------------------------------------+
| 调用方应用层（例如 RaftProxy 迁移层 / 独立服务 / 单元测试）           |
| - 自定义业务逻辑 + 薄 I/O Awaiter（可选桥接 EventLoop 或 RPC）        |
+-------------------------------------------------------------------+
                |  co_await Task<T> / WhenAll / AsyncScope / AsyncMutex
                v
+-------------------------------------------------------------------+
| [Layer 3] 高层组合子与异步同步原语                                   |
| - SyncWait (阻塞等待顶层 Task，禁止在 Executor/EventLoop 线程内调用) |
| - AsyncScope (非阻塞 Spawn(Task<void>) + Join() 结构化并发作用域)   |
| - WhenAll (并发等待多任务，支持 void / T& / 异常安全 / 空输入)        |
| - AsyncEvent / AsyncMutex / AsyncChannel<T> (无线程阻塞原语)        |
+-------------------------------------------------------------------+
                |  Post / Resume(coroutine_handle<>)
                v
+-------------------------------------------------------------------+
| [Layer 2] 调度器抽象与内置执行器                                     |
| - Executor 纯虚接口: Post(std::function<void()>) / Resume(handle)   |
| - InlineExecutor (原地执行 + 可选 trampoline 防深递归)               |
| - ThreadPoolExecutor (优雅排空 Stop()，强异常保证)                   |
| - SwitchTo(Executor&) (Awaitable 切换当前协程执行器)                 |
| - FromCallback (shared_ptr 状态 + 单写者 + 三态原子防丢唤醒)         |
| - Cancellation (std::stop_token + stop_callback 安全生命周期)       |
+-------------------------------------------------------------------+
                |  promise_type / coroutine_handle<>
                v
+-------------------------------------------------------------------+
| [Layer 1] 核心协程原语                                              |
| - Task<T> / Task<void> / Task<T&> (惰性启动、&&-only、对称转移)      |
| - Generator<T> (co_yield C++20 input iterator + sentinel)         |
+-------------------------------------------------------------------+
```

---

## 3. 对外暴露接口与解耦边界

### 3.1 禁止事项

- **禁止**在 `common/coro/` 中 `#include` 任何 `trade_engine/*`、`raft_storage/*`、`common/net/*` 或 `common/tcmalloc_lite/*` 头文件。
- **禁止**在 `Executor` 或 `Task<T>` 中硬编码 `epoll`、`io_uring`、socket fd 或特定网络库对象。

### 3.2 最小核心 API 轮廓（`namespace te::coro`）

```cpp
// 1. 极简调度器接口（命名统一：Post + Resume + SwitchTo）
class Executor {
 public:
  virtual ~Executor() = default;
  virtual void Post(std::function<void()> task) = 0;  // 强异常保证：要么入队成功要么抛出且未入队
  virtual void Resume(std::coroutine_handle<> h) {
    if (!h || h.done()) return;
    Post([h]() mutable { h.resume(); });
  }
};

inline auto SwitchTo(Executor& exec);  // 切换当前协程到目标执行器

// 2. 惰性单次任务（move-only，[[nodiscard]]，仅允许 && 方式 co_await）
template <typename T = void>
class [[nodiscard]] Task;

// 3. 顶层驱动：阻塞 SyncWait 与非阻塞结构化并发 AsyncScope
template <typename T>
T SyncWait(Task<T>&& task);

class AsyncScope {
 public:
  void Spawn(Task<void>&& task);
  Task<void> Join();
};

// 4. 组合子与回调桥接
template <typename... Tasks>
auto WhenAll(Tasks&&... tasks);  // void 映射为 VoidResult{}，T& 映射为 std::reference_wrapper<T>

template <typename T = void, typename StartFn>
auto FromCallback(StartFn&& start_fn);
```

### 3.3 后续与 TradeEngine 的组装方向

1. **迁移/适配 `RaftProxy`**：在 `RaftProxy` 侧实现 `EventLoopExecutor : public te::coro::Executor`（封装 `QueueInLoop`），并用 `AsyncScope` 替代当前 `proxy_server.cc` 中的手动 `drain_task_.reset()` 技巧。
2. **与 `common/net` 联动**：调用方提供薄 Awaiter 桥接 `TcpConnection` / `TimerQueue` 回调（待 `common/net` 实现完成后联调）。
3. **不在 `MatchEngine` 核心撮合热路径强制使用**：撮合核心保持单线程确定性状态机。

---

## 4. 关键机制与并发/生命期不变量

- **`Task<T>` 结果存储与 `noexcept`**：
  - 使用索引访问的 `std::variant<std::monostate, StorageT, std::exception_ptr>` 或手动 `union`（避免 `T` 为 `std::exception_ptr` / `std::monostate` 时 `std::get<T>` 编译错误）；`static_assert(!std::is_const_v<T>)`。
  - `final_suspend()`、`FinalAwaiter` 所有方法、`unhandled_exception()` 及移动构造/赋值均为 `noexcept`；移动赋值检查 `this != &other`。
  - **在途销毁前置条件**：`Task<T>` 仅允许在未启动或已完成（`!started || handle_.done()`）时析构，Debug 下断言；已移走的空 `Task` 被 `co_await` 时抛 `std::logic_error`。
  - `operator co_await()` 仅提供 `&&` 重载，天然支持 move-only 返回值并防止误二次 `co_await`。
- **对称转移与 GCC 13.3.0 ASan Trampoline**：
  - 优化构建（`-O2`）下 `FinalAwaiter::await_suspend` 返回 `std::coroutine_handle<>` 实现 $O(1)$ 栈；针对 GCC 13.3.0 在 `-O0`/ASan 下抑制尾调用的问题，提供 `thread_local` trampoline 队列兜底（在 Debug/ASan 宏下启用或由顶层驱动使用）。
- **`SyncWait` 安全退出**：
  - `SyncWaitTask::final_suspend()` 必须保持挂起并在其 `await_suspend()` 中释放同步原语（当前实现采用 `std::mutex` 持锁下 `cv.notify_one()`，杜绝 C++20 `std::binary_semaphore` 唤醒即销毁竞态），杜绝主线程提前销毁栈帧导致 UAF。
  - **禁止**在 `ThreadPoolExecutor` 工作线程或单线程 `EventLoop` 线程上调用 `SyncWait`（易导致池饥饿/自死锁）。
- **`FromCallback` 四步单写者状态机（`std::shared_ptr<State>`）**：
  - `called_`（`atomic<bool>`）+ `state_`（`kPending` / `kSuspended` / `kCompleted`）+ `continuation_`。
  - 回调路径：`if (called_.exchange(true, relaxed)) return;` → 写 `result_`/`ex_` → `prev = state_.exchange(kCompleted, acq_rel);` → 若 `prev == kSuspended` 则 `continuation_.resume()`。
  - `await_suspend(h)`：先写 `continuation_ = h;` → 调用 `start_fn(cb)`（若抛异常且 `called_` 未置位则走完成路径）→ `CAS(kPending -> kSuspended, acq_rel, acquire)`，失败（已 `kCompleted`）返回 `false` 原地继续。
- **`WhenAll` 并发不变量**：
  - 原子计数初始为 **`N + 1`**，所有子任务启动完后父协程减 1（消除快任务提前唤醒父协程的竞态）；空 `vector` 短路返回。
  - 多子任务同时抛异常通过 `std::atomic<bool> has_error_` 单写者或每槽 `exception_ptr` 数组保护；即便某个子任务提前抛异常，也必须等全部 `N` 个子任务到达 `final_suspend()` 后再恢复父协程销毁帧。
- **`AsyncEvent` / `AsyncMutex` / `AsyncChannel<T>`**：
  - `AsyncEvent::Reset()` 必须使用 `CAS(kSet, nullptr)`（禁止直接 `store(nullptr)` 丢弃等待链表）。
  - `AsyncEvent::Set()` 与 `AsyncMutex::Unlock()` **必须先读 `next = waiter->next_` 再 `resume()`**，且 `resume()` 后**绝不再访问 `this`**。
  - `AsyncMutex` 使用双链表（原子 LIFO 栈入队 + 持有者反转成 FIFO 链表出队）避免饥饿；`ScopedLock()` 直接返回产生 `AsyncLockGuard` 的 `Awaiter`。
  - `AsyncChannel<T>` 内部采用**短临界区 `std::mutex`**（不叠加 `AsyncMutex`），弹出等待者并**释放锁后再 `resume()`**（杜绝自死锁）；`Send(T)` 返回 `bool`（关闭为 `false`），`Close()` 同时唤醒所有读写等待者且 `Receive()` 先排空缓冲再返回 `std::nullopt`。
- **`std::stop_callback` 取消安全**：
  - `stop_callback` 构造时可能同步触发；`~stop_callback()` 在其他线程执行回调时会阻塞（**严禁持锁析构**）；取消与正常完成必须共享同一原子 `called_` 旗标保证只恢复一次，且在 `await_resume()` 前完成 `reset()`。
- **自定义帧分配钩子 caveats**：
  - 自定义 `promise_type::operator new` 通常会**抑制 HALO**（且 GCC 13.3.0 HALO 能力弱于 Clang）；若对接池分配器，需使用**编译期策略**（禁止运行时切换全局指针导致跨分配器释放），并提供带 `size_t` 参数的 `operator delete(void*, size_t)`。

---

## 5. 目录结构规范

```text
common/coro/
├── CMakeLists.txt
├── coro_technical_design.md
├── coro_feature_record.md
├── include/te/coro/
│   ├── executor.h
│   ├── inline_executor.h
│   ├── thread_pool_executor.h
│   ├── task.h
│   ├── generator.h
│   ├── sync_wait.h
│   ├── async_scope.h
│   ├── when_all.h
│   ├── callback_awaiter.h
│   ├── cancellation.h
│   ├── async_event.h
│   ├── async_mutex.h
│   └── async_channel.h
├── src/
│   └── thread_pool_executor.cc
└── tests/
    ├── unit/
    └── bench/
```
