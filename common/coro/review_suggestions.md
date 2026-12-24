# `common/coro` 代码审查建议汇总

本文档记录 Phase 0–1（`F0.1`、`F1.1`–`F1.4`）独立代码审查（Reviewer）提出、但不阻塞当前提交的改进建议与边界提醒，供后续阶段统一评审并决定是否采纳。

> 状态说明：`待决定`（未采纳）/ `已采纳` / `已忽略`。后续 Phase 2–4 的非阻塞审查建议也可继续追加至本文档。

---

## F0.1：初始化 `common/coro` CMake 工程（`7c27623`）

| 级别 | 位置 | 建议内容 | 状态 |
| --- | --- | --- | --- |
| `[SUGGESTION]` | `CMakeLists.txt` | `te_coro_headers` 通过 `INTERFACE` 传播 sanitizer 编译/链接选项（含 `-fno-omit-frame-pointer`）；独立构建测试合理，未来若新增 `install()` 导出规则，建议用 `$<BUILD_INTERFACE:...>` 包裹避免泄漏 `-fsanitize=...`。 | 待决定 |
| `[SUGGESTION]` | `CMakeLists.txt` | 当 `TE_CORO_BUILD_TESTS=ON`（嵌入场景或 `-DBUILD_TESTING=OFF`）时未调用 `enable_testing()`；若父工程未启用 CTest 则不会注册测试，建议明确文档说明或按需保护。 | 待决定 |
| `[SUGGESTION]` | `tests/CMakeLists.txt` | `setarch x86_64 -R` 硬编码了架构且假设 `setarch` 可用；非 x86_64 Linux 环境启用 TSan 前建议增加 `CMAKE_SYSTEM_NAME` / `CMAKE_SYSTEM_PROCESSOR`（或 `find_program`）条件判断。 | 待决定 |
| `[NIT]` | `CMakeLists.txt` | `te_coro_headers` 已 `INTERFACE` 链接 `Threads::Threads`，`te_coro` 又 `PUBLIC` 链接了一次，可去掉重复项。 | 待决定 |
| `[NIT]` | `CMakeLists.txt` | `file(WRITE "${_te_coro_probe_src}" ...)` 每次 configure 都会重写探针文件；可移入 `if(NOT DEFINED TE_CORO_HAS_COROUTINE)` 并分离 `bindir`。 | 待决定 |
| `[NIT]` | `CMakeLists.txt`、`tests/CMakeLists.txt` | `-Wall -Wextra -Wpedantic -Werror` 未做编译器家族判断（如 MSVC）。 | 待决定 |
| `[NIT]` | `tests/smoke_test.cc` | `get_return_object()` 标为 `noexcept`，但 C++20 标准未强制要求 `from_promise` 为 `noexcept`（主流标准库实现均不抛异常）。 | 待决定 |

---

## F1.1：`Task<T>` 基础框架（`606e45e`）

> 注：Reviewer 提出的 "`await_resume()` 内提前销毁帧" 与 "抽取 `TaskBase` 消除 `Task<T>`/`Task<void>` 重复" 以及 `Task<std::exception_ptr>` 返回空指针用例，已在 **F1.2 / F1.3** 中采纳落地。

| 级别 | 位置 | 建议内容 | 状态 |
| --- | --- | --- | --- |
| `[SUGGESTION]` | `tests/unit/task_test.cc` | 补充移动构造可能抛异常的 `T` 用例，验证 `result_.emplace<1>(std::move(value))` 抛异常时由 `unhandled_exception()` 接管并覆盖 `valueless_by_exception` 状态。 | 待决定 |
| `[SUGGESTION]` | `tests/unit/task_test.cc` | 补充将空 `Task` 移动赋值覆盖有效未启动 `Task<T>` / `Task<void>` 的用例，确认旧帧安全销毁且目标变为 `!valid()`。 | 待决定 |

---

## F1.2：对称转移与 Trampoline 兜底（`570a45b`）

| 级别 | 位置 | 建议内容 | 状态 |
| --- | --- | --- | --- |
| `[SUGGESTION]` | `include/te/coro/task.h` | `Trampoline::Transfer` 为 `noexcept`，而 `Trampoline::Resume` 未标 `noexcept`（两处异常契约风格不统一）；且若未来放开 `noexcept`，`ActiveGuard` 复位 `active = false` 时需同步清空 `queue`（`head = tail = count = 0` 并置空槽位），避免残留旧/悬垂句柄被下次调用执行。 | 待决定 |
| `[SUGGESTION]` | `include/te/coro/task.h` | `ThreadState::queue[64]` 满队时直接 `return target;` 会抢占队列中已排队的 64 个任务并恢复递归栈增长；纯 `Task` 链式 `co_await` 深度最多为 1，但后续引入扇出原语（`WhenAll` / `AsyncEvent` / `AsyncChannel`）时建议评估是否改为 Debug 断言或无界/链式兜底并补多句柄入队测试。 | 待决定 |
| `[SUGGESTION]` | `include/te/coro/task.h` | GCC 对 `-O1` 也定义 `__OPTIMIZE__=1`，但 `-foptimize-sibling-calls` 默认仅在 `-O2`/`-O3`/`-Os` 启用；已在注释说明 `-O1` 需显式传 `-DTE_CORO_USE_TRAMPOLINE=1`。后续如在 CMake/README 补充构建矩阵说明可一并写明。 | 待决定 |
| `[SUGGESTION]` | `include/te/coro/task.h`（面向 **F2.6**） | 若父协程在自身 `child.Awaiter::await_suspend` 内启动 `Transfer(child)`，`child` 完成并在同一循环重入父协程且父协程在 `final_suspend` 立即自销毁（`AsyncScope` 典型模式），需在 **F2.6** 补充 ASan `-O0` 下的自销毁协程测试验证。 | 待决定 |
| `[SUGGESTION]` | `tests/unit/task_trampoline_test.cc` | `TestDeepVoidChainAndStackDepth()` 与 `TestTrampolineResumeHelper()` 建议断言采样地址 `!= 0`（防假阳性 `AbsDiff(0, 0) < 4096`），并补充 `up_drift` 校验、协程内 `co_await std::suspend_always{}` 后外部恢复用例，以及 `queue` 多句柄积压/满队路径测试。 | 待决定 |
| `[NIT]` | `tests/unit/task_trampoline_test.cc` | `TestImmediateFrameDestroyOnResume()` 异常路径的 `use_count() == 1` 是在 `try` 栈展开后检查，无法唯一证明 `DestroyGuard` 提前销毁（正常路径已证明）。 | 待决定 |
| `[NIT]` | `include/te/coro/task.h` | `Trampoline::Resume` 未显式判断 `target == std::noop_coroutine()`；同一二进制内各 TU 需保持 `TE_CORO_USE_TRAMPOLINE` 取值一致以避免 `inline` 函数 ODR 风险。 | 待决定 |

---

## F1.3：`Task<T&>` 引用特化与 `TaskBase` 去重（`ef76e44`）

| 级别 | 位置 | 建议内容 | 状态 |
| --- | --- | --- | --- |
| `[SUGGESTION]` | `include/te/coro/task.h` | `detail::TaskBase` 的析构函数当前为 `public` 非虚，理论上有切片或通过基类指针 `delete` 风险；建议将 `~TaskBase()` 收紧为 `protected`（无需在 `Task` 子类手写 `~Task()`）。 | 待决定 |
| `[NIT]` | `include/te/coro/task.h` | `TaskValuePromise::ConsumeResult()` 使用 `std::move(std::get<2>(result_))`，可统一为与 `TaskVoidPromise`/`TaskRefPromise` 一致的 `std::exchange(std::get<2>(result_), nullptr)`。 | 待决定 |
| `[NIT]` | `tests/unit/task_test.cc` | 可补充 `Task<void>` / `Task<const int&>` 的 `Awaiter` 不可直接构造断言、`CanReturnValue` 对隐式转换临时对象（如 `double` 对 `Task<const int&>`）与派生类左/右值的测试，以及移动赋值覆盖未启动 `Task<int&>` 的泄漏检查。 | 待决定 |

---

## F1.4：`Generator<T>` 惰性序列生成器（`bee3986`）

| 级别 | 位置 | 建议内容 | 状态 |
| --- | --- | --- | --- |
| `[SUGGESTION]` | `include/te/coro/generator.h` | `Generator<MoveOnly>` 走 `kIsMutableLValueRef == false` 分支，`Iterator::operator*()` 返回 `const MoveOnly&`，无法直接 `for (auto x : gen)` 或 `std::move(*it)` 移出元素。如需消费 `MoveOnly` 值（对齐 C++23 `std::generator<T>`），可扩展非 `const` 引用/右值引用访问路径；否则在类注释明确只读契约。 | 待决定 |
| `[SUGGESTION]` | `include/te/coro/generator.h`、`tests/unit/generator_test.cc` | `generator.h` 注释写 "`begin()` should be called at most once per `Generator` instance."，但 `TestMoveSemantics()` 在 `g2.begin()` 消费两项后移动给 `g3` 又调用了 `g3.begin()` 期待得到第 3 项。建议统一契约（说明二次 `begin()` 会推进并使旧迭代器失效，或修正测试并可选加 Debug `started_` 断言）。 | 待决定 |
| `[SUGGESTION]` | `include/te/coro/generator.h` | `Iterator` 为 move-only 且 `operator++(int)` 返回 `void`、无 `operator==(Iterator, Iterator)`，建议移除 `iterator_category = std::input_iterator_tag`，仅保留 C++20 `iterator_concept = std::input_iterator_tag`（对齐 C++23 `std::generator::iterator`），避免向旧 C++17 STL 算法错误承诺可拷贝性。 | 待决定 |
| `[NIT]` | `include/te/coro/generator.h` | `Generator::operator=(Generator&&)` 可先 `old = std::exchange(handle_, std::exchange(other.handle_, nullptr))` 再 `if (old) old.destroy()`，保证析构期间若发生重入观测 `*this` 已处于新状态。 | 待决定 |
| `[NIT]` | `tests/unit/generator_test.cc` | 补充 `Iterator` 移动赋值与自移动赋值断言。 | 待决定 |

---

## F2.1：`SyncWait(Task<T>&&)`

> 注：Reviewer 检出的 `[BLOCKER]`（`std::binary_semaphore` C++20 wake-and-destroy 竞态）及 `!task.done()` 校验、`std::exchange` 风格统一与 `Trampoline` 重入文档说明，均已在提交前修复并通过复审。

| 级别 | 位置 | 建议内容 | 状态 |
| --- | --- | --- | --- |
| `[SUGGESTION]` | `tests/unit/sync_wait_test.cc` | 可补充：多层嵌套跨线程异常传播、重载 `operator&` 的 `Task<T&>`、`!std::is_invocable_v` 校验 `SyncWaitPromise<int&>::return_value(int&&) = delete`、超 SSO 长度 `std::string` 移动用例，以及已 `done()` 任务抛 `std::logic_error` 用例。 | 待决定 |
| `[NIT]` | `coro_technical_design.md`、`coro_feature_record.md` | 同步更新文档中对 `std::binary_semaphore` 的推荐文案（已统一改为持锁 `cv_.notify_one()` 的 `mutex` + `condition_variable`）。 | 待决定 |

---

## F2.2：`Executor`、`InlineExecutor` 与 `SwitchTo(Executor&)`

> 注：Reviewer 检出的 `[BLOCKER]`（`Trampoline::Resume` 丢弃满队溢出返回值）及注释契约说明、80 路扇出单测，均已在提交前修复并通过复审。

| 级别 | 位置 | 建议内容 | 状态 |
| --- | --- | --- | --- |
| `[SUGGESTION]` | `tests/unit/executor_test.cc` | 可补充 `InlineExecutor::Post` 抛异常透传测试及多线程并发调用 `GetInlineExecutor()` 的轻测。 | 待决定 |
| `[NIT]` | `include/te/coro/executor.h` | `SwitchToAwaiter(Executor&)` 可按需改为私有构造 + `friend SwitchTo`；`Executor::Resume` 中 lambda 的 `mutable` 在 C++20 下非必需。 | 待决定 |

---

## F2.3：`ThreadPoolExecutor` 轻量多线程执行器

| 级别 | 位置 | 建议内容 | 状态 |
| --- | --- | --- | --- |
| `[SUGGESTION]` | `include/te/coro/thread_pool_executor.h` | 类注释仅说明并发析构与 `Post()` 需外部同步；若外部线程 E1 正在 `Stop()` 尚未返回时 E2 提前完成 `Stop()` 并析构对象，E1 会访问已销毁的 `mu_`/`done_cv_`。建议将注释扩展为 "concurrently with calls to `Post` or an in-flight `Stop`"。 | 待决定 |
| `[SUGGESTION]` | `tests/unit/thread_pool_executor_test.cc` | 补充“多工作线程并发 `Stop()`”、“工作线程与外部线程并发 `Stop()`”及 `ThreadPoolExecutor(1)` 自 `detach` 专项压测用例。 | 待决定 |
| `[NIT]` | `src/thread_pool_executor.cc` | 在 `WorkerScope` 注释说明“仅支持单层工作线程进入”（当前 API 无法嵌套）。 | 待决定 |
| `[NIT]` | `tests/unit/thread_pool_executor_test.cc` | `make_coro` 中 `(void)idx;` 未使用；`thread_counts.size() >= 2u` 防抖合理但较弱。 | 待决定 |

---

## F2.4：`FromCallback` 通用回调桥接

| 级别 | 位置 | 建议内容 | 状态 |
| --- | --- | --- | --- |
| `[SUGGESTION]` | `include/te/coro/callback_awaiter.h` | `SetException(nullptr)` 在 Release 下行为不一致（`Callback<T>` 调 `rethrow_exception(nullptr)` UB，`Callback<void>` 静默成功）。建议统一契约（如早退忽略或 `std::terminate()`）。 | 待决定 |
| `[SUGGESTION]` | `include/te/coro/callback_awaiter.h` | `SetValue(T value)` 按值传参在 xvalue/拷贝回退类型下有额外移动/拷贝且调用点构造可能逃过 `try/catch`；后续可考虑改为 `const T&` + `T&&` 重载（仍兼容 `{1, 2}` 花括号初始化）。 | 待决定 |
| `[SUGGESTION]` | `tests/unit/callback_awaiter_test.cc` | `TestDeferredCallbackAfterStartFnReturns` 中 `Callback<int> trigger = *holder;` 多持有一份引用，改为 `(*holder)(777)` 可真正压测 `resume()` 内 `CallbackState` 归零释放。 | 待决定 |
| `[NIT]` | `include/te/coro/callback_awaiter.h` | 在 `await_suspend` 补充 `assert(state_->state_.load(relaxed) == kPending)` 防重复 `co_await` 同一 `CallbackAwaiter`。 | 待决定 |
| `[NIT]` | `tests/unit/callback_awaiter_test.cc` | 两处 `EXPECT_EQ` 在 `join()` 前早返回；可补充 `{1, 2}` 花括号、`void` 并发异常竞争等用例。 | 待决定 |

---

## F2.5：协作式取消支持

| 级别 | 位置 | 建议内容 | 状态 |
| --- | --- | --- | --- |
| `[SUGGESTION]` | `tests/unit/cancellation_test.cc` | `TestConcurrentCancelAndValueRaceStress` 与 `TestConcurrentCancelDuringRegistration` 中断言失败提前返回前需先 `join()` 线程，防止 `std::terminate()` 掩盖失败信息。 | 待决定 |
| `[SUGGESTION]` | `include/te/coro/cancellation.h` | 两类 Awaiter 可删除移动构造（C++17+ 有保证拷贝消除），或在文档注明“仅允许在挂起前移动”。 | 待决定 |
| `[SUGGESTION]` | `tests/unit/cancellation_test.cc` | 可补充 `void` 版本并发取消/完成压测、挂起前移动构造运行期校验，以及同一 `CancellationSource` 上多协程并发 `WaitForCancellation`。 | 待决定 |
| `[NIT]` | `include/te/coro/cancellation.h` | `CancelCallbackState` 标 `noexcept` 但 `OperationCancelled{}` 构造 `std::runtime_error` 非严格 `noexcept`；两个 Awaiter 的 `await_ready`/`await_suspend` 略有不对称（可补注释）。 | 待决定 |

---

## F2.6：`AsyncScope` 非阻塞结构化并发作用域

| 级别 | 位置 | 建议内容 | 状态 |
| --- | --- | --- | --- |
| `[SUGGESTION]` | `include/te/coro/async_scope.h` | 可将 `MakeScopedTask` 移至 `++active_` 加锁之前（`initial_suspend = suspend_always`，后续全 `noexcept`），消除失败回滚路径与短暂 `ActiveCount() == 1` 假象。 | 待决定 |
| `[SUGGESTION]` | `tests/unit/async_scope_test.cc` | `TestSpawnInvalidTaskThrows` 未直接覆盖 `task.done()` 分支（已覆盖 empty 与 moved-from）。 | 待决定 |
| `[NIT]` | `include/te/coro/async_scope.h` | `has_error_` 与 `bool(first_error_)` 严格等价，可省去；并发契约注释可补充“同一批次 `Join()` 返回后再开始下一轮复用”。 | 待决定 |

---

## F3.1：`WhenAll` 并发等待组合子

| 级别 | 位置 | 建议内容 | 状态 |
| --- | --- | --- | --- |
| `[SUGGESTION]` | `tests/unit/when_all_test.cc` | 可补充：同构 `std::vector<Task<const int&>>`、异构 `WhenAll` 中 `Task<void>` 抛异常、同构 `vector<Task<void>>` 多并发异常按序重抛。 | 待决定 |
| `[NIT]` | `include/te/coro/when_all.h` | `Trampoline::Resume` 未标 `noexcept` 而 `WhenAllChildTask::Start` 标 `noexcept`（可统一契约）；`WhenAllVectorAwaiter::slots_` 对小类型存在潜在伪共享（Phase 4 压测后按需评估）。 | 待决定 |

---

## F3.2：`AsyncEvent`（Manual-Reset 协程事件）

| 级别 | 位置 | 建议内容 | 状态 |
| --- | --- | --- | --- |
| `[SUGGESTION]` | `tests/unit/async_event_test.cc` | 多等待者销毁测试目前由最后一个唤醒者销毁 `AsyncEvent`，可补充由**首个**唤醒者销毁以更充分压测 `Set()` 后续迭代不访问 `this`。 | 待决定 |
| `[SUGGESTION]` | `tests/unit/async_event_test.cc` | `TestHappensBeforePayloadVisibility` 可在所有等待者挂起后由另一线程写 `payload` 并 `Set()`，稳定覆盖跨线程发布。 | 待决定 |
| `[NIT]` | `include/te/coro/async_event.h` | `IsSet()` 可加 `[[nodiscard]]`；`await_suspend` 的 CAS `memory_order_release` 可补简短注释说明依赖 C++20 release sequence。 | 待决定 |

---

## F3.3：`AsyncMutex`（双链表 FIFO 防饥饿异步互斥锁）

| 级别 | 位置 | 建议内容 | 状态 |
| --- | --- | --- | --- |
| `[SUGGESTION]` | `tests/unit/async_mutex_test.cc` | 可补充：持锁期间 `co_await SwitchTo(pool)` 跨线程迁移后再 `Unlock()` 的压测，以及用空 guard 移动赋值覆盖已持锁 guard 的断言。 | 待决定 |
| `[NIT]` | `include/te/coro/async_mutex.h` | `AsyncLockGuard::operator=(&&)` 可先 `old = std::exchange(mutex_, std::exchange(other.mutex_, nullptr))` 再 `old->Unlock()`；`AsyncLockGuard(AsyncMutex*)` 构造可补注释说明 adopt ownership 语义。 | 待决定 |

---

## F3.4：`AsyncChannel<T>`（短锁 + 锁外唤醒有界通道）

> 注：Reviewer 检出的 `[BLOCKER]`（`std::deque::push_back` 异常丢元素并破坏 FIFO 不变量）已通过替换为预分配定长环形缓冲 `std::vector<std::optional<T>>` 根治，并补充了 `send_waiters_.Empty()` 防御条件、`nothrow_move_constructible` 契约说明及 `capacity == 1` MPMC 压测，复审 `PASS`。

| 级别 | 位置 | 建议内容 | 状态 |
| --- | --- | --- | --- |
| `[SUGGESTION]` | `tests/unit/async_channel_test.cc` | 可补充：自定义可抛 move 类型测试 `ReceiveAwaiter` 异常路径、以及多线程同时调用 `Close()` 的 TSan 压测。 | 待决定 |
| `[NIT]` | `include/te/coro/async_channel.h` | `Send(T value)` 按值传入后对大对象多一次 move；`Close() noexcept` 若唤醒未吞异常的自定义裸协程将触发 `std::terminate()`（与 `AsyncEvent`/`AsyncMutex` 一致）。 | 待决定 |

---

## F4.1：协程切换与帧分配性能基准测试

| 级别 | 位置 | 建议内容 | 状态 |
| --- | --- | --- | --- |
| `[SUGGESTION]` | `tests/bench/coro_bench.cc` | `Refill()` 先链入 `free_list_` 再 `chunks_.push_back`，建议先 `push_back` 或 `reserve` 避免 `bad_alloc` 悬垂。 | 待决定 |
| `[SUGGESTION]` | `tests/bench/coro_bench.cc` | `MakeLargePolicyWork` 中 `+ scratch[511] - scratch[511]` 可能被优化消除导致帧缩至 `<= 256B`，建议真实累加或 `volatile` 读出。 | 待决定 |
| `[SUGGESTION]` | `tests/bench/coro_bench.cc` | `ThreadPoolExecutor` 基准可在 `Clock::now()` 前预热 worker 线程。 | 待决定 |
| `[NIT]` | `tests/bench/coro_bench.cc` | 移除未使用的 `<cstring>`、`done_target` 参数，简化 `cfg.smoke ? 2000 : 2000`。 | 待决定 |

---

## F4.2：零反向依赖与 Mock EventLoop 联调示例

> 注：Reviewer 检出的 `[BLOCKER]`（`resumed_on_bg_count == kRequests` 的 fast-completion flaky 断言）已通过 `BgReleaseGate` + `loop.QueueInLoop` 确定性放行同步修复并移除未使用的 `PendingFunctorCount()`，TSan 连跑 20/20 通过，复审 `PASS`。

| 级别 | 位置 | 建议内容 | 状态 |
| --- | --- | --- | --- |
| `[SUGGESTION]` | `tests/unit/mock_event_loop_test.cc` | `RunOnce()` 执行完 `functors` 后可重检 `quit_` 再推进定时器；两次 `QueueInLoop` 可合并到同一 lambda 消除隐式 FIFO 顺序依赖。 | 待决定 |
| `[NIT]` | `tests/unit/mock_event_loop_test.cc` | `BindToCurrentThread()` 在 `loop_thread` 闭包与 `loop.Run()` 中各调用一次（幂等），可简短注释。 | 待决定 |
