#include "te/coro/executor.h"
#include "te/coro/inline_executor.h"
#include "te/coro/sync_wait.h"
#include "te/coro/task.h"

#include <atomic>
#include <condition_variable>
#include <coroutine>
#include <cstdio>
#include <functional>
#include <mutex>
#include <queue>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using te::coro::Executor;
using te::coro::GetInlineExecutor;
using te::coro::InlineExecutor;
using te::coro::SwitchTo;
using te::coro::SyncWait;
using te::coro::Task;

#define EXPECT_TRUE(cond)                                                \
    do {                                                                 \
        if (!(cond)) {                                                   \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, \
                         #cond);                                         \
            return false;                                                \
        }                                                                \
    } while (0)

#define EXPECT_EQ(lhs, rhs) EXPECT_TRUE((lhs) == (rhs))

// Simple manual queue executor that records Post/Resume invocations.
class MockExecutor final : public Executor {
public:
    void Post(std::function<void()> task) override {
        ++post_count;
        if (!task) {
            return;
        }
        queue.push(std::move(task));
    }

    void Resume(std::coroutine_handle<> h) override {
        ++resume_call_count;
        Executor::Resume(h);
    }

    int DrainAll() {
        int executed = 0;
        while (!queue.empty()) {
            auto task = std::move(queue.front());
            queue.pop();
            task();
            ++executed;
        }
        return executed;
    }

    std::size_t pending() const noexcept { return queue.size(); }

    int post_count = 0;
    int resume_call_count = 0;
    std::queue<std::function<void()>> queue;
};

// Executor that only overrides Post and relies on base Executor::Resume guards.
class CountingBaseResumeExecutor final : public Executor {
public:
    void Post(std::function<void()> task) override {
        ++post_count;
        if (task) {
            tasks.push_back(std::move(task));
        }
    }

    void DrainAll() {
        for (std::size_t i = 0; i < tasks.size(); ++i) {
            auto fn = std::move(tasks[i]);
            if (fn) {
                fn();
            }
        }
        tasks.clear();
    }

    int post_count = 0;
    std::vector<std::function<void()>> tasks;
};

// Single-worker-thread executor for verifying real cross-thread SwitchTo.
class SingleThreadExecutor final : public Executor {
public:
    SingleThreadExecutor() : worker_([this]() { Run(); }) {}

    ~SingleThreadExecutor() override { Stop(); }

    SingleThreadExecutor(const SingleThreadExecutor&) = delete;
    SingleThreadExecutor& operator=(const SingleThreadExecutor&) = delete;

    void Post(std::function<void()> task) override {
        if (!task) {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (stopping_) {
                throw std::runtime_error("executor stopped");
            }
            queue_.push(std::move(task));
        }
        cv_.notify_one();
    }

    void Stop() {
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (stopping_) {
                return;
            }
            stopping_ = true;
        }
        cv_.notify_all();
        if (worker_.joinable()) {
            worker_.join();
        }
    }

    std::thread::id thread_id() const noexcept { return worker_.get_id(); }

private:
    void Run() {
        while (true) {
            std::function<void()> task;
            {
                std::unique_lock<std::mutex> lock(mu_);
                cv_.wait(lock,
                         [this]() { return stopping_ || !queue_.empty(); });
                if (queue_.empty()) {
                    return;
                }
                task = std::move(queue_.front());
                queue_.pop();
            }
            task();
        }
    }

    std::mutex mu_;
    std::condition_variable cv_;
    std::queue<std::function<void()>> queue_;
    bool stopping_ = false;
    std::thread worker_;
};

// Executor that enforces a capacity limit and throws with strong guarantee.
class BoundedFailingExecutor final : public Executor {
public:
    explicit BoundedFailingExecutor(std::size_t max_tasks)
        : max_tasks_(max_tasks) {}

    void Post(std::function<void()> task) override {
        if (!task) {
            return;
        }
        if (queue_.size() >= max_tasks_) {
            ++failed_posts;
            throw std::runtime_error("executor queue full");
        }
        queue_.push(std::move(task));
        ++succeeded_posts;
    }

    void DrainAll() {
        while (!queue_.empty()) {
            auto task = std::move(queue_.front());
            queue_.pop();
            task();
        }
    }

    std::size_t pending() const noexcept { return queue_.size(); }

    int succeeded_posts = 0;
    int failed_posts = 0;

private:
    std::size_t max_tasks_;
    std::queue<std::function<void()>> queue_;
};

// Minimal manually managed coroutine for testing Resume() handle states.
struct ManualCoro {
    struct promise_type {
        ManualCoro get_return_object() noexcept {
            return ManualCoro{
                std::coroutine_handle<promise_type>::from_promise(*this)};
        }
        std::suspend_always initial_suspend() const noexcept { return {}; }
        std::suspend_always final_suspend() const noexcept { return {}; }
        void return_void() const noexcept {}
        void unhandled_exception() noexcept { std::terminate(); }
    };

    explicit ManualCoro(std::coroutine_handle<promise_type> h) noexcept
        : handle(h) {}
    ManualCoro(const ManualCoro&) = delete;
    ManualCoro& operator=(const ManualCoro&) = delete;
    ManualCoro(ManualCoro&& other) noexcept
        : handle(std::exchange(other.handle, {})) {}
    ManualCoro& operator=(ManualCoro&& other) noexcept {
        if (this != &other) {
            if (handle) {
                handle.destroy();
            }
            handle = std::exchange(other.handle, {});
        }
        return *this;
    }
    ~ManualCoro() {
        if (handle) {
            handle.destroy();
        }
    }

    std::coroutine_handle<promise_type> handle;
};

ManualCoro MakeStepCoro(int* counter) {
    ++(*counter);
    co_return;
}

ManualCoro MakeLoopCoro(InlineExecutor& exec, int iterations, int* counter) {
    for (int i = 0; i < iterations; ++i) {
        co_await SwitchTo(exec);
        ++(*counter);
    }
    co_return;
}

Task<void> RecordOrderCoro(MockExecutor& exec, std::vector<int>* order,
                           int id) {
    order->push_back(id * 10 + 1);
    co_await SwitchTo(exec);
    order->push_back(id * 10 + 2);
    co_await SwitchTo(exec);
    order->push_back(id * 10 + 3);
    co_return;
}

// Fire-and-forget driver helper for launching independent Task<void> instances
// on a MockExecutor in FIFO order testing.
struct DetachedDriver {
    struct promise_type {
        DetachedDriver get_return_object() noexcept { return {}; }
        std::suspend_never initial_suspend() const noexcept { return {}; }
        std::suspend_never final_suspend() const noexcept { return {}; }
        void return_void() const noexcept {}
        void unhandled_exception() noexcept { std::terminate(); }
    };
};

DetachedDriver LaunchOn(Task<void> task, int* done_count) {
    co_await std::move(task);
    ++(*done_count);
}

bool TestMockExecutorSchedulingOrder() {
    MockExecutor mock;
    std::vector<int> order;
    int done_count = 0;

    LaunchOn(RecordOrderCoro(mock, &order, 1), &done_count);
    LaunchOn(RecordOrderCoro(mock, &order, 2), &done_count);

    // Both coroutines ran phase 1 and suspended at the first SwitchTo.
    EXPECT_EQ(order.size(), 2u);
    EXPECT_EQ(order[0], 11);
    EXPECT_EQ(order[1], 21);
    EXPECT_EQ(mock.resume_call_count, 2);
    EXPECT_EQ(mock.post_count, 2);
    EXPECT_EQ(mock.pending(), 2u);
    EXPECT_EQ(done_count, 0);

    // Drain in FIFO order: both execute phase 2, re-post, then phase 3.
    const int executed = mock.DrainAll();
    EXPECT_EQ(executed, 4);
    EXPECT_EQ(mock.pending(), 0u);
    EXPECT_EQ(mock.resume_call_count, 4);
    EXPECT_EQ(mock.post_count, 4);
    EXPECT_EQ(done_count, 2);

    const std::vector<int> expected = {11, 21, 12, 22, 13, 23};
    EXPECT_EQ(order, expected);
    return true;
}

bool TestMockExecutorThreadSwitch() {
    SingleThreadExecutor worker_a;
    SingleThreadExecutor worker_b;

    const auto main_tid = std::this_thread::get_id();
    EXPECT_TRUE(worker_a.thread_id() != main_tid);
    EXPECT_TRUE(worker_b.thread_id() != main_tid);
    EXPECT_TRUE(worker_a.thread_id() != worker_b.thread_id());

    std::thread::id observed_initial{};
    std::thread::id observed_a{};
    std::thread::id observed_b{};
    std::thread::id observed_a_again{};

    auto coro = [&]() -> Task<int> {
        observed_initial = std::this_thread::get_id();
        co_await SwitchTo(worker_a);
        observed_a = std::this_thread::get_id();
        co_await SwitchTo(worker_b);
        observed_b = std::this_thread::get_id();
        co_await SwitchTo(worker_a);
        observed_a_again = std::this_thread::get_id();
        co_return 99;
    };

    const int result = SyncWait(coro());
    EXPECT_EQ(result, 99);
    EXPECT_EQ(observed_initial, main_tid);
    EXPECT_EQ(observed_a, worker_a.thread_id());
    EXPECT_EQ(observed_b, worker_b.thread_id());
    EXPECT_EQ(observed_a_again, worker_a.thread_id());
    return true;
}

bool TestExecutorResumeGuards() {
    CountingBaseResumeExecutor exec;

    // Null handle must not call Post.
    exec.Resume(std::coroutine_handle<>{});
    EXPECT_EQ(exec.post_count, 0);

    // std::noop_coroutine() must not call Post.
    exec.Resume(std::noop_coroutine());
    EXPECT_EQ(exec.post_count, 0);

    // Already-completed handle must not call Post.
    int count_done = 0;
    ManualCoro done_coro = MakeStepCoro(&count_done);
    done_coro.handle.resume();
    EXPECT_TRUE(done_coro.handle.done());
    EXPECT_EQ(count_done, 1);
    exec.Resume(done_coro.handle);
    EXPECT_EQ(exec.post_count, 0);

    // Valid suspended handle should call Post exactly once and run when drained.
    int count_live = 0;
    ManualCoro live_coro = MakeStepCoro(&count_live);
    EXPECT_TRUE(!live_coro.handle.done());
    exec.Resume(live_coro.handle);
    EXPECT_EQ(exec.post_count, 1);
    EXPECT_EQ(count_live, 0);

    exec.DrainAll();
    EXPECT_EQ(count_live, 1);
    EXPECT_TRUE(live_coro.handle.done());

    // Calling Resume again after completion must not call Post.
    exec.Resume(live_coro.handle);
    EXPECT_EQ(exec.post_count, 1);
    return true;
}

bool TestInlineExecutorPostAndGuards() {
    InlineExecutor exec;
    EXPECT_TRUE(&GetInlineExecutor() == &GetInlineExecutor());

    // SwitchToAwaiter contract check.
    auto awaiter = SwitchTo(exec);
    EXPECT_TRUE(!awaiter.await_ready());

    // Empty std::function must be safely ignored.
    exec.Post({});
    exec.Post(std::function<void()>{});

    // Non-empty Post executes synchronously on caller thread.
    const auto caller_tid = std::this_thread::get_id();
    std::thread::id post_tid{};
    int post_value = 0;
    exec.Post([&]() {
        post_tid = std::this_thread::get_id();
        post_value = 42;
    });
    EXPECT_EQ(post_tid, caller_tid);
    EXPECT_EQ(post_value, 42);

    // Resume guards: null, noop, and completed handles.
    exec.Resume(std::coroutine_handle<>{});
    exec.Resume(std::noop_coroutine());

    int done_count = 0;
    ManualCoro done_coro = MakeStepCoro(&done_count);
    done_coro.handle.resume();
    EXPECT_TRUE(done_coro.handle.done());
    exec.Resume(done_coro.handle);
    EXPECT_EQ(done_count, 1);

    // Valid suspended handle resumes immediately.
    int live_count = 0;
    ManualCoro live_coro = MakeStepCoro(&live_count);
    exec.Resume(live_coro.handle);
    EXPECT_EQ(live_count, 1);
    EXPECT_TRUE(live_coro.handle.done());

    // co_await SwitchTo(inline_exec) and GetInlineExecutor().
    std::thread::id tid_after_local{};
    std::thread::id tid_after_global{};
    auto coro = [&]() -> Task<int> {
        co_await SwitchTo(exec);
        tid_after_local = std::this_thread::get_id();
        co_await SwitchTo(GetInlineExecutor());
        tid_after_global = std::this_thread::get_id();
        co_return 7;
    };
    EXPECT_EQ(SyncWait(coro()), 7);
    EXPECT_EQ(tid_after_local, caller_tid);
    EXPECT_EQ(tid_after_global, caller_tid);
    return true;
}

bool TestPostExceptionPropagation() {
    // Case 1: Caught inside the coroutine via try/catch around co_await.
    {
        BoundedFailingExecutor failing(0);
        bool caught = false;
        bool reached_after = false;
        std::string what_msg;

        auto coro = [&]() -> Task<void> {
            try {
                co_await SwitchTo(failing);
                reached_after = true;
            } catch (const std::runtime_error& ex) {
                caught = true;
                what_msg = ex.what();
            }
        };

        SyncWait(coro());
        EXPECT_TRUE(caught);
        EXPECT_TRUE(!reached_after);
        EXPECT_EQ(what_msg, "executor queue full");
        EXPECT_EQ(failing.succeeded_posts, 0);
        EXPECT_EQ(failing.failed_posts, 1);
        EXPECT_EQ(failing.pending(), 0u);
    }

    // Case 2: Uncaught inside coroutine propagates to caller of SyncWait.
    {
        BoundedFailingExecutor failing(0);
        bool caught_outer = false;

        auto coro = [&]() -> Task<int> {
            co_await SwitchTo(failing);
            co_return 1;
        };

        try {
            (void)SyncWait(coro());
        } catch (const std::runtime_error& ex) {
            caught_outer = std::string(ex.what()) == "executor queue full";
        }
        EXPECT_TRUE(caught_outer);
        EXPECT_EQ(failing.failed_posts, 1);
        EXPECT_EQ(failing.pending(), 0u);
    }

    // Case 3: Strong exception guarantee — already queued tasks remain intact,
    // failing post leaves queue unchanged, and draining still completes them.
    {
        BoundedFailingExecutor bounded(1);
        int ran = 0;
        bounded.Post([&]() { ++ran; });
        EXPECT_EQ(bounded.pending(), 1u);
        EXPECT_EQ(bounded.succeeded_posts, 1);

        bool caught = false;
        auto coro = [&]() -> Task<void> {
            try {
                co_await SwitchTo(bounded);
            } catch (const std::runtime_error&) {
                caught = true;
            }
        };
        SyncWait(coro());
        EXPECT_TRUE(caught);
        EXPECT_EQ(bounded.pending(), 1u);
        EXPECT_EQ(bounded.succeeded_posts, 1);
        EXPECT_EQ(bounded.failed_posts, 1);

        bounded.DrainAll();
        EXPECT_EQ(ran, 1);
        EXPECT_EQ(bounded.pending(), 0u);
    }

    return true;
}

Task<int> NestedSwitchChain(InlineExecutor& exec, int depth) {
    co_await SwitchTo(exec);
    if (depth == 0) {
        co_return 0;
    }
    co_return 1 + co_await NestedSwitchChain(exec, depth - 1);
}

bool TestInlineExecutorDeepSwitchChain() {
    constexpr int kDepth = 5000;
    InlineExecutor exec;

    // 1. Direct loop starting from InlineExecutor::Resume (outer trampoline).
    int loop_count = 0;
    ManualCoro loop_coro = MakeLoopCoro(exec, kDepth, &loop_count);
    exec.Resume(loop_coro.handle);
    EXPECT_TRUE(loop_coro.handle.done());
    EXPECT_EQ(loop_count, kDepth);

    // 2. Loop inside SyncWait (trampoline already active from TaskAwaiter).
    auto sync_loop = [&]() -> Task<int> {
        int count = 0;
        for (int i = 0; i < kDepth; ++i) {
            co_await SwitchTo(exec);
            ++count;
        }
        co_return count;
    };
    EXPECT_EQ(SyncWait(sync_loop()), kDepth);

    // 3. Nested Task<int> chain performing SwitchTo at every level.
    EXPECT_EQ(SyncWait(NestedSwitchChain(exec, kDepth)), kDepth);
    return true;
}

ManualCoro MakeFanOutDispatcher(InlineExecutor& exec,
                                std::vector<ManualCoro>* targets) {
    for (auto& target : *targets) {
        exec.Resume(target.handle);
    }
    co_return;
}

bool TestInlineExecutorTrampolineFanOutOverflow() {
    // Exceed Trampoline's 64-entry ring buffer within a single active
    // trampoline step and confirm every coroutine is resumed exactly once.
    constexpr std::size_t kFanOut = 80;
    InlineExecutor exec;

    std::vector<int> run_counts(kFanOut, 0);
    std::vector<ManualCoro> targets;
    targets.reserve(kFanOut);
    for (std::size_t i = 0; i < kFanOut; ++i) {
        targets.push_back(MakeStepCoro(&run_counts[i]));
    }

    ManualCoro dispatcher = MakeFanOutDispatcher(exec, &targets);
    exec.Resume(dispatcher.handle);
    EXPECT_TRUE(dispatcher.handle.done());

    for (std::size_t i = 0; i < kFanOut; ++i) {
        EXPECT_TRUE(targets[i].handle.done());
        EXPECT_EQ(run_counts[i], 1);
    }
    return true;
}

}  // namespace

int main() {
    struct TestCase {
        const char* name;
        bool (*fn)();
    };

    const TestCase tests[] = {
        {"MockExecutorSchedulingOrder", TestMockExecutorSchedulingOrder},
        {"MockExecutorThreadSwitch", TestMockExecutorThreadSwitch},
        {"ExecutorResumeGuards", TestExecutorResumeGuards},
        {"InlineExecutorPostAndGuards", TestInlineExecutorPostAndGuards},
        {"PostExceptionPropagation", TestPostExceptionPropagation},
        {"InlineExecutorDeepSwitchChain", TestInlineExecutorDeepSwitchChain},
        {"InlineExecutorTrampolineFanOutOverflow",
         TestInlineExecutorTrampolineFanOutOverflow},
    };

    int failed = 0;
    for (const auto& test : tests) {
        if (!test.fn()) {
            std::fprintf(stderr, "FAILED: %s\n", test.name);
            ++failed;
        }
    }
    if (failed != 0) {
        std::fprintf(stderr, "%d test(s) failed\n", failed);
        return 1;
    }
    std::printf("All %zu executor tests passed.\n",
                sizeof(tests) / sizeof(tests[0]));
    return 0;
}
