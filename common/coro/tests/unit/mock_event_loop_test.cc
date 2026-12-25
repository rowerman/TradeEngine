#include "te/coro/async_scope.h"
#include "te/coro/callback_awaiter.h"
#include "te/coro/executor.h"
#include "te/coro/task.h"
#include "te/coro/when_all.h"

#include <atomic>
#include <cassert>
#include <condition_variable>
#include <cstddef>
#include <cstdio>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using te::coro::AsyncScope;
using te::coro::Callback;
using te::coro::Executor;
using te::coro::FromCallback;
using te::coro::SwitchTo;
using te::coro::Task;
using te::coro::VoidResult;
using te::coro::WhenAll;

#define EXPECT_TRUE(cond)                                                \
    do {                                                                 \
        if (!(cond)) {                                                   \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, \
                         #cond);                                         \
            return false;                                                \
        }                                                                \
    } while (0)

#define EXPECT_EQ(lhs, rhs) EXPECT_TRUE((lhs) == (rhs))

// ============================================================================
// Minimal single-threaded Mock EventLoop (simulates an external network loop
// with QueueInLoop, tick-based RunAfter timers, and callback-based AsyncEcho).
// ============================================================================
class MockEventLoop {
public:
    using Functor = std::function<void()>;
    using RpcCallback = std::function<void(std::string, std::exception_ptr)>;

    MockEventLoop() : loop_thread_id_(std::this_thread::get_id()) {}

    MockEventLoop(const MockEventLoop&) = delete;
    MockEventLoop& operator=(const MockEventLoop&) = delete;

    // Bind loop thread identity when running the loop on a dedicated thread.
    // Must be called before any cross-thread callers invoke IsInLoopThread().
    void BindToCurrentThread() noexcept {
        loop_thread_id_.store(std::this_thread::get_id(),
                              std::memory_order_release);
    }

    bool IsInLoopThread() const noexcept {
        return std::this_thread::get_id() ==
               loop_thread_id_.load(std::memory_order_acquire);
    }

    void AssertInLoopThread() const noexcept {
        assert(IsInLoopThread() && "MockEventLoop accessed outside loop thread");
    }

    void QueueInLoop(Functor fn) {
        if (!fn) {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(mu_);
            pending_functors_.push_back(std::move(fn));
        }
        cv_.notify_one();
    }

    void RunAfter(std::size_t ticks, Functor fn) {
        if (!fn) {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(mu_);
            timers_.push_back(TimerEntry{current_tick_ + ticks, std::move(fn)});
        }
        cv_.notify_one();
    }

    void AsyncEcho(std::string payload, bool should_fail,
                   std::size_t delay_ticks, RpcCallback cb) {
        if (!cb) {
            return;
        }
        RunAfter(delay_ticks,
                 [payload = std::move(payload), should_fail,
                  cb = std::move(cb)]() mutable {
                     if (should_fail) {
                         cb("", std::make_exception_ptr(std::runtime_error(
                                    "mock rpc error: " + payload)));
                     } else {
                         cb("echo:" + payload, nullptr);
                     }
                 });
    }

    // Executes one iteration: drains currently queued functors, then advances
    // one tick if timers are pending and invokes due timer callbacks.
    // Returns true if any functor ran or any timer was pending/fired.
    bool RunOnce() {
        AssertInLoopThread();

        std::vector<Functor> functors;
        {
            std::lock_guard<std::mutex> lock(mu_);
            functors.swap(pending_functors_);
        }

        bool did_work = !functors.empty();
        for (auto& fn : functors) {
            fn();
        }
        if (quit_.load(std::memory_order_acquire)) {
            return did_work;
        }

        std::vector<Functor> due_timers;
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (!timers_.empty()) {
                did_work = true;
                ++current_tick_;
                std::vector<TimerEntry> remaining;
                remaining.reserve(timers_.size());
                for (auto& entry : timers_) {
                    if (entry.deadline <= current_tick_) {
                        due_timers.push_back(std::move(entry.fn));
                    } else {
                        remaining.push_back(std::move(entry));
                    }
                }
                timers_.swap(remaining);
            }
        }

        for (auto& fn : due_timers) {
            fn();
        }
        return did_work;
    }

    void RunUntilIdle() {
        AssertInLoopThread();
        while (!quit_.load(std::memory_order_acquire)) {
            if (!RunOnce()) {
                break;
            }
        }
    }

    // Drives the event loop on the current thread until Quit() is called.
    void Run() {
        BindToCurrentThread();
        while (!quit_.load(std::memory_order_acquire)) {
            if (!RunOnce()) {
                std::unique_lock<std::mutex> lock(mu_);
                cv_.wait(lock, [this] {
                    return quit_.load(std::memory_order_acquire) ||
                           !pending_functors_.empty() || !timers_.empty();
                });
            }
        }
    }

    void Quit() noexcept {
        {
            std::lock_guard<std::mutex> lock(mu_);
            quit_.store(true, std::memory_order_release);
        }
        cv_.notify_all();
    }

    std::size_t CurrentTick() const noexcept {
        std::lock_guard<std::mutex> lock(mu_);
        return current_tick_;
    }

private:
    struct TimerEntry {
        std::size_t deadline = 0;
        Functor fn{};
    };

    std::atomic<std::thread::id> loop_thread_id_{};
    std::atomic<bool> quit_{false};

    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::size_t current_tick_ = 0;
    std::vector<Functor> pending_functors_;
    std::vector<TimerEntry> timers_;
};

// ============================================================================
// Thin adapters bridging MockEventLoop <-> te::coro (zero changes to core).
// ============================================================================
class MockEventLoopExecutor final : public Executor {
public:
    explicit MockEventLoopExecutor(MockEventLoop& loop) noexcept
        : loop_(loop) {}

    void Post(std::function<void()> task) override {
        loop_.QueueInLoop(std::move(task));
    }

private:
    MockEventLoop& loop_;
};

[[nodiscard]] auto AsyncDelay(MockEventLoop& loop, std::size_t ticks) {
    return FromCallback<void>([&loop, ticks](Callback<void> cb) {
        loop.RunAfter(ticks, [cb = std::move(cb)]() mutable { cb.SetValue(); });
    });
}

[[nodiscard]] auto AsyncRpc(MockEventLoop& loop, std::string payload,
                            bool should_fail = false,
                            std::size_t delay_ticks = 1) {
    return FromCallback<std::string>(
        [&loop, payload = std::move(payload), should_fail,
         delay_ticks](Callback<std::string> cb) mutable {
            loop.AsyncEcho(
                std::move(payload), should_fail, delay_ticks,
                [cb = std::move(cb)](std::string response,
                                     std::exception_ptr ex) mutable {
                    if (ex) {
                        cb.SetException(std::move(ex));
                    } else {
                        cb.SetValue(std::move(response));
                    }
                });
        });
}

Task<void> DelayTask(MockEventLoop& loop, std::size_t ticks) {
    co_await AsyncDelay(loop, ticks);
}

Task<std::string> RpcTask(MockEventLoop& loop, std::string payload,
                          bool should_fail = false,
                          std::size_t delay_ticks = 1) {
    co_return co_await AsyncRpc(loop, std::move(payload), should_fail,
                                delay_ticks);
}

// ============================================================================
// Tests
// ============================================================================

// Named coroutine functions avoid the C++20 coroutine-lambda pitfall where
// the temporary lambda object is destroyed at the first suspension point.
Task<void> BasicWorkerCoro(MockEventLoop& loop,
                           MockEventLoopExecutor& loop_exec,
                           bool& ok_all_on_loop, bool& delay_completed,
                           bool& rpc_error_caught, std::string& rpc_result,
                           std::string& rpc_error_msg, std::size_t& start_tick,
                           std::size_t& finish_tick) {
    co_await SwitchTo(loop_exec);
    ok_all_on_loop = ok_all_on_loop && loop.IsInLoopThread();
    loop.AssertInLoopThread();

    start_tick = loop.CurrentTick();
    co_await AsyncDelay(loop, 3);
    ok_all_on_loop = ok_all_on_loop && loop.IsInLoopThread();
    finish_tick = loop.CurrentTick();
    delay_completed = true;

    rpc_result = co_await AsyncRpc(loop, "ping", false, 2);
    ok_all_on_loop = ok_all_on_loop && loop.IsInLoopThread();

    try {
        (void)co_await AsyncRpc(loop, "bad_req", true, 1);
    } catch (const std::runtime_error& e) {
        rpc_error_caught = true;
        rpc_error_msg = e.what();
    }
    ok_all_on_loop = ok_all_on_loop && loop.IsInLoopThread();
}

Task<void> JoinAndQuitCoro(MockEventLoop& loop,
                           MockEventLoopExecutor& loop_exec,
                           AsyncScope& target_scope, bool& joined,
                           bool& ok_all_on_loop) {
    co_await SwitchTo(loop_exec);
    ok_all_on_loop = ok_all_on_loop && loop.IsInLoopThread();
    co_await target_scope.Join();
    ok_all_on_loop = ok_all_on_loop && loop.IsInLoopThread();
    joined = true;
    loop.Quit();
}

bool TestBasicAdaptersAndThreadAffinity() {
    MockEventLoop loop;
    MockEventLoopExecutor loop_exec(loop);
    AsyncScope scope;

    bool ok_all_on_loop = true;
    bool delay_completed = false;
    bool rpc_error_caught = false;
    std::string rpc_result;
    std::string rpc_error_msg;
    std::size_t start_tick = 0;
    std::size_t finish_tick = 0;

    scope.Spawn(BasicWorkerCoro(loop, loop_exec, ok_all_on_loop,
                                delay_completed, rpc_error_caught, rpc_result,
                                rpc_error_msg, start_tick, finish_tick));

    bool joined = false;
    AsyncScope driver_scope;
    driver_scope.Spawn(
        JoinAndQuitCoro(loop, loop_exec, scope, joined, ok_all_on_loop));

    loop.RunUntilIdle();

    EXPECT_TRUE(ok_all_on_loop);
    EXPECT_TRUE(delay_completed);
    EXPECT_EQ(finish_tick - start_tick, 3U);
    EXPECT_EQ(rpc_result, "echo:ping");
    EXPECT_TRUE(rpc_error_caught);
    EXPECT_EQ(rpc_error_msg, "mock rpc error: bad_req");
    EXPECT_TRUE(joined);
    EXPECT_EQ(scope.ActiveCount(), 0U);
    EXPECT_EQ(driver_scope.ActiveCount(), 0U);
    return true;
}

Task<void> FanOutWorkerCoro(int i, MockEventLoop& loop,
                            MockEventLoopExecutor& loop_exec,
                            std::vector<std::string>& results,
                            int& completed_workers, bool& all_on_loop_thread) {
    co_await SwitchTo(loop_exec);
    all_on_loop_thread = all_on_loop_thread && loop.IsInLoopThread();
    loop.AssertInLoopThread();

    const std::size_t delay = static_cast<std::size_t>((i % 4) + 1);
    std::string single =
        co_await AsyncRpc(loop, "w" + std::to_string(i), false, delay);
    all_on_loop_thread = all_on_loop_thread && loop.IsInLoopThread();

    // Heterogeneous WhenAll fan-out: two RPCs + one timer delay.
    auto [a, delayed, b] = co_await WhenAll(
        RpcTask(loop, "a" + std::to_string(i), false, 1), DelayTask(loop, 2),
        RpcTask(loop, "b" + std::to_string(i), false, 3));
    (void)static_cast<VoidResult>(delayed);
    all_on_loop_thread = all_on_loop_thread && loop.IsInLoopThread();

    // Homogeneous WhenAll fan-out.
    std::vector<Task<std::string>> batch;
    batch.reserve(3);
    for (int j = 0; j < 3; ++j) {
        batch.push_back(RpcTask(loop,
                                std::to_string(i) + ":" + std::to_string(j),
                                false, static_cast<std::size_t>(j + 1)));
    }
    std::vector<std::string> batch_res = co_await WhenAll(std::move(batch));
    all_on_loop_thread = all_on_loop_thread && loop.IsInLoopThread();

    results[static_cast<std::size_t>(i)] =
        single + "|" + a + "|" + b + "|" + batch_res[0] + "," + batch_res[1] +
        "," + batch_res[2];
    ++completed_workers;
}

bool TestAsyncScopeConcurrentRpcFanOut() {
    MockEventLoop loop;
    MockEventLoopExecutor loop_exec(loop);
    AsyncScope scope;

    constexpr int kWorkers = 24;
    // Loop-thread-only state mutated without any mutex because every coroutine
    // switches onto and executes exclusively on the EventLoop thread.
    std::vector<std::string> results(kWorkers);
    int completed_workers = 0;
    bool all_on_loop_thread = true;

    for (int i = 0; i < kWorkers; ++i) {
        scope.Spawn(FanOutWorkerCoro(i, loop, loop_exec, results,
                                     completed_workers, all_on_loop_thread));
    }

    bool joined = false;
    AsyncScope driver_scope;
    driver_scope.Spawn(
        JoinAndQuitCoro(loop, loop_exec, scope, joined, all_on_loop_thread));

    loop.RunUntilIdle();

    EXPECT_TRUE(all_on_loop_thread);
    EXPECT_TRUE(joined);
    EXPECT_EQ(completed_workers, kWorkers);
    EXPECT_EQ(scope.ActiveCount(), 0U);
    EXPECT_EQ(driver_scope.ActiveCount(), 0U);

    for (int i = 0; i < kWorkers; ++i) {
        const std::string idx = std::to_string(i);
        const std::string expected = "echo:w" + idx + "|echo:a" + idx +
                                     "|echo:b" + idx + "|echo:" + idx +
                                     ":0,echo:" + idx + ":1,echo:" + idx + ":2";
        EXPECT_EQ(results[static_cast<std::size_t>(i)], expected);
    }
    return true;
}

Task<void> ErrorRpcWorkerCoro(int i, bool should_fail, MockEventLoop& loop,
                              MockEventLoopExecutor& loop_exec, int& finished,
                              bool& all_on_loop) {
    co_await SwitchTo(loop_exec);
    all_on_loop = all_on_loop && loop.IsInLoopThread();
    std::string reply =
        co_await AsyncRpc(loop, "req" + std::to_string(i), should_fail,
                          static_cast<std::size_t>((i % 3) + 1));
    (void)reply;
    all_on_loop = all_on_loop && loop.IsInLoopThread();
    ++finished;
}

Task<void> ReuseAfterErrorCoro(MockEventLoop& loop,
                               MockEventLoopExecutor& loop_exec,
                               bool& reused_ok) {
    co_await SwitchTo(loop_exec);
    std::string r = co_await AsyncRpc(loop, "after_err", false, 1);
    reused_ok = (r == "echo:after_err");
}

Task<void> ErrorJoinAndReuseCoro(MockEventLoop& loop,
                                 MockEventLoopExecutor& loop_exec,
                                 AsyncScope& scope, bool& saw_exception,
                                 std::string& caught_msg, bool& reused_ok,
                                 bool& all_on_loop) {
    co_await SwitchTo(loop_exec);
    try {
        co_await scope.Join();
    } catch (const std::runtime_error& e) {
        saw_exception = true;
        caught_msg = e.what();
    }
    all_on_loop = all_on_loop && loop.IsInLoopThread();

    // Scope remains reusable after Join() clears the captured error.
    scope.Spawn(ReuseAfterErrorCoro(loop, loop_exec, reused_ok));
    co_await scope.Join();
    loop.Quit();
}

bool TestAsyncScopeRpcErrorPropagation() {
    MockEventLoop loop;
    MockEventLoopExecutor loop_exec(loop);
    AsyncScope scope;

    constexpr int kTasks = 8;
    int finished = 0;
    bool all_on_loop = true;

    for (int i = 0; i < kTasks; ++i) {
        const bool should_fail = (i == 3 || i == 6);
        scope.Spawn(ErrorRpcWorkerCoro(i, should_fail, loop, loop_exec,
                                       finished, all_on_loop));
    }

    bool saw_exception = false;
    std::string caught_msg;
    bool reused_ok = false;

    AsyncScope driver_scope;
    driver_scope.Spawn(ErrorJoinAndReuseCoro(loop, loop_exec, scope,
                                             saw_exception, caught_msg,
                                             reused_ok, all_on_loop));

    loop.RunUntilIdle();

    EXPECT_TRUE(all_on_loop);
    EXPECT_EQ(finished, kTasks - 2);
    EXPECT_TRUE(saw_exception);
    EXPECT_TRUE(caught_msg.find("mock rpc error:") == 0);
    EXPECT_TRUE(reused_ok);
    EXPECT_EQ(scope.ActiveCount(), 0U);
    EXPECT_EQ(driver_scope.ActiveCount(), 0U);
    return true;
}

struct BgReleaseGate {
    std::mutex mu;
    std::condition_variable cv;
    bool ready = false;
};

Task<void> CrossThreadWorkerCoro(int i, MockEventLoop& loop,
                                 MockEventLoopExecutor& loop_exec,
                                 std::mutex& bg_mu,
                                 std::vector<std::thread>& bg_threads,
                                 std::vector<std::thread::id>& bg_thread_ids,
                                 std::vector<std::string>& loop_results,
                                 std::atomic<int>& resumed_on_bg_count,
                                 std::atomic<int>& back_on_loop_count) {
    co_await SwitchTo(loop_exec);
    loop.AssertInLoopThread();

    std::string payload = "io_" + std::to_string(i);
    std::string response = co_await FromCallback<std::string>(
        [&loop, &bg_mu, &bg_threads, &bg_thread_ids,
         payload](Callback<std::string> cb) {
            loop.AssertInLoopThread();
            auto gate = std::make_shared<BgReleaseGate>();
            {
                std::lock_guard<std::mutex> lock(bg_mu);
                bg_threads.emplace_back([&bg_mu, &bg_thread_ids, payload, gate,
                                         cb = std::move(cb)]() mutable {
                    {
                        std::lock_guard<std::mutex> tid_lock(bg_mu);
                        bg_thread_ids.push_back(std::this_thread::get_id());
                    }
                    {
                        std::unique_lock<std::mutex> gate_lock(gate->mu);
                        gate->cv.wait(gate_lock,
                                      [&gate] { return gate->ready; });
                    }
                    cb.SetValue("bg_done:" + payload);
                });
            }
            // Queue the release onto the EventLoop so it runs strictly after
            // await_suspend() finishes CAS(kPending -> kSuspended), making
            // resumption on the background thread 100% deterministic.
            loop.QueueInLoop([gate] {
                {
                    std::lock_guard<std::mutex> gate_lock(gate->mu);
                    gate->ready = true;
                }
                gate->cv.notify_one();
            });
        });

    // Immediately after FromCallback completes, execution is on
    // the background IO thread that invoked cb.SetValue().
    if (!loop.IsInLoopThread()) {
        resumed_on_bg_count.fetch_add(1, std::memory_order_relaxed);
    }

    // Safely hop back onto the EventLoop thread before touching
    // loop-local non-atomic state.
    co_await SwitchTo(loop_exec);
    if (loop.IsInLoopThread()) {
        back_on_loop_count.fetch_add(1, std::memory_order_relaxed);
        loop_results.push_back(std::move(response));
    }
}

Task<void> CrossThreadJoinCoro(MockEventLoop& loop,
                               MockEventLoopExecutor& loop_exec,
                               AsyncScope& scope,
                               std::atomic<bool>& join_done) {
    co_await SwitchTo(loop_exec);
    co_await scope.Join();
    join_done.store(true, std::memory_order_release);
    loop.Quit();
}

bool TestCrossThreadCallbackSwitchBackToLoop() {
    MockEventLoop loop;
    MockEventLoopExecutor loop_exec(loop);
    AsyncScope scope;

    std::atomic<bool> loop_ready{false};
    std::thread loop_thread([&] {
        loop.BindToCurrentThread();
        loop_ready.store(true, std::memory_order_release);
        loop.Run();
    });

    while (!loop_ready.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }

    constexpr int kRequests = 16;
    std::mutex bg_mu;
    std::vector<std::thread> bg_threads;
    bg_threads.reserve(kRequests);
    std::vector<std::thread::id> bg_thread_ids;
    bg_thread_ids.reserve(kRequests);

    // Loop-thread-owned state: accessed ONLY after SwitchTo(loop_exec).
    std::vector<std::string> loop_results;
    std::atomic<int> resumed_on_bg_count{0};
    std::atomic<int> back_on_loop_count{0};
    std::atomic<bool> join_done{false};

    // Kick off coroutines from an external caller thread via QueueInLoop.
    loop.QueueInLoop([&] {
        loop.AssertInLoopThread();
        for (int i = 0; i < kRequests; ++i) {
            scope.Spawn(CrossThreadWorkerCoro(
                i, loop, loop_exec, bg_mu, bg_threads, bg_thread_ids,
                loop_results, resumed_on_bg_count, back_on_loop_count));
        }
    });

    // Wait for all spawned requests to finish and quit the loop.
    AsyncScope driver_scope;
    loop.QueueInLoop([&] {
        driver_scope.Spawn(
            CrossThreadJoinCoro(loop, loop_exec, scope, join_done));
    });

    loop_thread.join();

    // Join all background IO threads before any captured state is destroyed.
    for (auto& t : bg_threads) {
        if (t.joinable()) {
            t.join();
        }
    }

    EXPECT_TRUE(join_done.load(std::memory_order_acquire));
    EXPECT_EQ(resumed_on_bg_count.load(std::memory_order_relaxed), kRequests);
    EXPECT_EQ(back_on_loop_count.load(std::memory_order_relaxed), kRequests);
    EXPECT_EQ(bg_thread_ids.size(), static_cast<std::size_t>(kRequests));
    EXPECT_EQ(loop_results.size(), static_cast<std::size_t>(kRequests));
    EXPECT_EQ(scope.ActiveCount(), 0U);
    EXPECT_EQ(driver_scope.ActiveCount(), 0U);

    // Every expected response arrived on the loop thread exactly once.
    for (int i = 0; i < kRequests; ++i) {
        const std::string expected = "bg_done:io_" + std::to_string(i);
        bool found = false;
        for (const auto& item : loop_results) {
            if (item == expected) {
                found = true;
                break;
            }
        }
        EXPECT_TRUE(found);
    }
    return true;
}

}  // namespace

int main() {
    bool ok = true;
    ok = ok && TestBasicAdaptersAndThreadAffinity();
    ok = ok && TestAsyncScopeConcurrentRpcFanOut();
    ok = ok && TestAsyncScopeRpcErrorPropagation();
    ok = ok && TestCrossThreadCallbackSwitchBackToLoop();
    if (!ok) {
        return 1;
    }
    std::printf("mock_event_loop_test PASSED\n");
    return 0;
}
