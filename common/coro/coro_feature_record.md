# 无栈协程库（coro）逐特性开发与验收清单

本清单将 `common/coro/` 拆分为 **5 个阶段（Phase 0–4）、17 个细粒度 Feature**，基于 **C++20 标准 `<coroutine>`**（不污染 C++17 模块），严格遵守 **零 Boost、零汇编、零业务耦合** 约束。

> **范围说明**：v1 聚焦核心任务、调度、`AsyncScope`/`WhenAll` 与异步同步原语；`WhenAny` 与定时超时组合子（`WithTimeout`）待与定时器后端衔接时按独立计划补充。

---

## Phase 0：工程脚手架与编译基线

### [x] F0.1 初始化 `common/coro` CMake 工程

- **目标**：搭建 `te_coro`（`STATIC`，含 `thread_pool_executor.cc`，alias `te::coro`；可选拆分 `te::coro_headers` `INTERFACE`），使用 `target_compile_features(... PUBLIC cxx_std_20)`，仅 `PRIVATE` 开启 `-Wall -Wextra -Wpedantic -Werror`，提供 ASan/TSan 测试支持（TSan 附带 **`setarch x86_64 -R`**）。
- **文件位置**：`CMakeLists.txt`、`include/te/coro/`、`src/`、`tests/`
- **核心约束**：不依赖 `boost`、`common/net`、`common/tcmalloc_lite` 或任何业务模块。
- **测试验收**：独立 `cmake -S common/coro -B build/coro` 构建并通过 `<coroutine>` 可用性 `smoke_test`。

---

## Phase 1：核心协程类型（`Task<T>` 与 `Generator<T>`）

### [x] F1.1 `Task<T>` 基础框架（惰性启动 + 索引结果 + `noexcept`）

- **目标**：实现 `Task<T>`（含 `Task<void>`），使用索引访问的 `std::variant<std::monostate, T, std::exception_ptr>`（或 `union`）支持 `T = std::exception_ptr`/`std::monostate` 及花括号 `co_return {a, b}`；`static_assert(!std::is_const_v<T>)`；严格 move-only（检查自移动赋值）、`[[nodiscard]]`、仅允许 `operator co_await() &&`；Debug 断言析构时非在途挂起。
- **文件位置**：`include/te/coro/task.h`
- **测试验收**：覆盖值返回、move-only 返回、花括号返回、异常原样重抛、移动空任务抛 `std::logic_error`、未执行即析构无泄漏（ASan）。

### [x] F1.2 对称转移（Symmetric Transfer）与 Debug/ASan Trampoline 兜底

- **目标**：`FinalAwaiter` 全方法 `noexcept`，返回 `continuation_`（或 `std::noop_coroutine()`）；针对 GCC 13.3.0 在 `-O0`/ASan 下抑制尾调用优化的问题，提供 `thread_local` trampoline 队列兜底。
- **文件位置**：`include/te/coro/task.h`
- **测试验收**：`-O2` 构建验证 100,000 层链式 `co_await` 栈深恒定；Debug/ASan 构建通过 trampoline 或 1k～5k 层深度校验零栈溢出。

### [x] F1.3 `Task<T&>` 引用特化

- **目标**：支持协程返回左值引用 `T&`（内部使用 `std::addressof` 存储 `T*`，禁止绑定局部临时对象）。
- **文件位置**：`include/te/coro/task.h`
- **测试验收**：单测验证引用返回值修改可见且无拷贝。

### [x] F1.4 `Generator<T>` 惰性序列生成器

- **目标**：实现 `co_yield` 驱动的 C++20 `input_iterator` + `std::default_sentinel_t` 生成器（`initial_suspend = suspend_always`，`yield_value` 存 `T*`，move-only，支持 `for (auto x : gen)`）。
- **文件位置**：`include/te/coro/generator.h`
- **测试验收**：生成无限序列前 N 项、异常在迭代时传播、提前 `break` 无泄漏。

---

## Phase 2：顶层驱动、调度器与取消机制

### [x] F2.1 `SyncWait(Task<T>&&)`

- **目标**：支持 `T`、`void`、`T&` 与 move-only；在 `SyncWaitTask::final_suspend()` 的 `await_suspend()` 中持锁执行 `cv.notify_one()`（替代 `std::binary_semaphore` 避免唤醒即销毁竞态），杜绝提前销毁栈帧 UAF；文档明确禁止在 `ThreadPoolExecutor`/`EventLoop` 线程内调用（Debug 下已接入 `ThreadPoolExecutor` 工作线程断言）。
- **文件位置**：`include/te/coro/sync_wait.h`
- **测试验收**：覆盖 `int`、`void`、`int&`、move-only、跨线程恢复与异常透传，TSan 零告警。

### [x] F2.2 `Executor` 抽象、`InlineExecutor` 与 `SwitchTo(Executor&)`

- **目标**：定义纯虚 `Executor`（`Post` 强异常保证；`Resume` 判空与 `done()`），实现 `InlineExecutor`（防深递归说明/可选 trampoline）及 `SwitchTo(Executor&)` Awaitable。
- **文件位置**：`include/te/coro/executor.h`、`inline_executor.h`
- **测试验收**：验证 `co_await SwitchTo(exec)` 正确调度与空句柄保护。

### [x] F2.3 `ThreadPoolExecutor` 轻量多线程执行器

- **目标**：实现固定线程数的线程池执行器，定义幂等 `Stop()` 契约（排空已入队任务、避免工作线程自 join、析构自动调用 `Stop()`）。
- **文件位置**：`include/te/coro/thread_pool_executor.h`、`src/thread_pool_executor.cc`
- **测试验收**：1000 个协程在 4 线程间切换执行，校验线程分布均匀、停机排空无帧泄漏、TSan 零告警。

### [x] F2.4 `FromCallback` 通用回调桥接（`shared_ptr<State>` + 单写者 + 三态原子）

- **目标**：支持 `T` 与 `void`；状态置于 `std::shared_ptr<State>`；使用 `called_`（单写者防并发重复回调写 `result_` 数据竞争）+ `state_`（`kPending`/`kSuspended`/`kCompleted`，`acq_rel`/`acquire`）；处理 `start_fn` 同步原地回调与抛异常场景。
- **文件位置**：`include/te/coro/callback_awaiter.h`
- **测试验收**：覆盖同步原地完成、跨线程完成、极短窗口竞争、并发重复回调忽略、`start_fn` 抛异常，TSan 零告警。

### [x] F2.5 协作式取消支持（`std::stop_token` + `stop_callback` 安全生命周期）

- **目标**：实现取消上下文与取消感知 Awaiter；`stop_callback` 与正常完成共享同一原子 `called_` 旗标确保仅恢复一次，且在 `await_resume()` 前且**未持锁时**执行 `reset()`（防同步触发与析构死锁）。
- **文件位置**：`include/te/coro/cancellation.h`
- **测试验收**：单测覆盖预取消 token（构造时同步触发）、异步并发取消与完成竞争，TSan 零告警。

### [x] F2.6 `AsyncScope` 非阻塞结构化并发作用域（`EventLoop` 刚需）

- **目标**：提供 `Spawn(Task<void>&&)` 与 `Task<void> Join()`，自动跟踪活跃任务计数并在子任务 `final_suspend()` 安全自清理，避免上层服务手工维护 `drain_task_.reset()` 技巧。
- **文件位置**：`include/te/coro/async_scope.h`
- **测试验收**：批量 `Spawn` 1000 个异步任务后 `co_await scope.Join()`，确认所有帧执行完毕且 ASan/TSan 零泄漏零竞争。

---

## Phase 3：组合子与异步同步原语

### [x] F3.1 `WhenAll` 并发等待组合子

- **目标**：支持异构 `WhenAll(Tasks&&...)`（`void` 映射为 `VoidResult{}`，`T&` 用 `reference_wrapper`/`T*`）与同构 `WhenAll(std::vector<Task<T>>)`（特化 `Task<void>` + 处理空 `vector`）；**计数初值 `N + 1`** 防提前唤醒；单写者原子旗标或每槽数组捕获异常；等待全部子任务完毕才恢复父协程。
- **文件位置**：`include/te/coro/when_all.h`
- **测试验收**：覆盖混合 `int`/`void`/`T&`、空 `vector`、多子任务并发抛异常，TSan/ASan 零竞态零泄漏。

### [x] F3.2 `AsyncEvent`（Manual-Reset 协程事件）

- **目标**：无锁原子等待者链表；`Reset()` 使用 **`CAS(kSet, nullptr)`**；`Set()` 遍历时**先读 `next` 再 `resume()`** 且 `resume()` 后绝不访问 `this`。
- **文件位置**：`include/te/coro/async_event.h`
- **测试验收**：多协程同时等待与并发 `Set`/`Reset`，`Set()` 后立即销毁 `AsyncEvent` 不触发 UAF（ASan/TSan）。

### [x] F3.3 `AsyncMutex`（双链表 FIFO 防饥饿异步互斥锁）

- **目标**：原子 LIFO 入队 + 持有者 `Unlock()` 反转成 FIFO 链表出队；`ScopedLock()` 直接返回产出 move-only `AsyncLockGuard` 的 `Awaiter`；`Unlock()` `resume()` 后绝不访问 `this`；文档明确挂起于 `ScopedLock()` 的协程不得被销毁。
- **文件位置**：`include/te/coro/async_mutex.h`
- **测试验收**：8 线程并发 200 协程各累加 1000 次结果严格精确，TSan 零告警。

### [x] F3.4 `AsyncChannel<T>`（短锁 + 锁外唤醒有界通道）

- **目标**：内部采用短临界区 `std::mutex`（**不在持锁状态下调用 `resume()`**），优先支持直接 handoff（含 move-only `T`）；`Send(T)` 返回 `bool`（关闭返回 `false`）；`Close()` 唤醒所有读写等待者且 `Receive()` 先排空缓冲再返回 `std::nullopt`；明确 `capacity > 0` 校验。
- **文件位置**：`include/te/coro/async_channel.h`
- **测试验收**：多生产者/多消费者协程并发压测零丢消息、关闭后双向等待者正确唤醒无死锁，TSan 零告警。

---

## Phase 4：基准测试与解耦验证

### [x] F4.1 协程切换与帧分配性能基准测试

- **目标**：测量 `Task` 链式 `co_await` 切换开销（ns/switch）、`AsyncMutex` 吞吐、`ThreadPoolExecutor` 调度 QPS，以及编译期策略定制 `promise_type::operator new`/`operator delete(void*, size_t)` 与默认堆分配对比（注明自定义 `operator new` 会抑制 HALO 且 GCC 13.3.0 HALO 有限）。
- **文件位置**：`tests/bench/coro_bench.cc`
- **测试验收**：产出可复现基准数据。

### [x] F4.2 零反向依赖与 Mock EventLoop 联调示例（仅放在 `tests/`）

- **目标**：在独立测试中用几十行适配器将 Mock `EventLoop` 桥接为 `Executor` + `AsyncScope` + `FromCallback`（待 `common/net` 完成后再补真实联调），验证 `common/coro` 核心源码零改动、零反向依赖。
- **测试验收**：`grep` 检查 `include/` 与 `src/` 无任何业务/网络/内存池头文件引用。
