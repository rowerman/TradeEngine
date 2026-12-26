#include "te/coro/cancellation.h"
#include "te/coro/sync_wait.h"
#include "te/coro/task.h"
#include "te/net/base/current_thread.h"
#include "te/net/event_loop.h"
#include "te/net/event_loop_thread.h"
#include "te/rpc/event_loop_executor.h"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <thread>
#include <vector>

namespace {

class Event {
public:
    void Signal() noexcept {
        std::lock_guard lock(mu_);
        signaled_ = true;
        cv_.notify_one();
    }

    void Wait() noexcept {
        std::unique_lock lock(mu_);
        cv_.wait(lock, [this]() { return signaled_; });
    }

    bool WaitFor(std::chrono::milliseconds timeout) noexcept {
        std::unique_lock lock(mu_);
        return cv_.wait_for(
            lock, timeout, [this]() { return signaled_; });
    }

private:
    std::mutex mu_;
    std::condition_variable cv_;
    bool signaled_{false};
};

bool Check(bool condition, const char* message) {
    if (!condition) {
        std::fprintf(
            stderr, "event_loop_executor_test failed: %s\n", message);
        return false;
    }
    return true;
}

void WaitForTest(Event& event, const char* message) {
    if (!event.WaitFor(std::chrono::seconds{10})) {
        std::fprintf(stderr, "event_loop_executor_test timed out: %s\n", message);
        std::_Exit(1);
    }
}

class TestDeadline {
public:
    explicit TestDeadline(const char* test_name)
        : thread_([this, test_name]() {
              std::unique_lock lock(mu_);
              if (!cv_.wait_for(
                      lock,
                      std::chrono::seconds{10},
                      [this]() { return finished_; })) {
                  std::fprintf(
                      stderr,
                      "event_loop_executor_test timed out: %s\n",
                      test_name);
                  std::_Exit(1);
              }
          }) {}

    ~TestDeadline() {
        {
            const std::lock_guard lock(mu_);
            finished_ = true;
        }
        cv_.notify_one();
        thread_.join();
    }

    TestDeadline(const TestDeadline&) = delete;
    TestDeadline& operator=(const TestDeadline&) = delete;

private:
    std::mutex mu_;
    std::condition_variable cv_;
    bool finished_{false};
    std::jthread thread_;
};

void WaitForLoopExit(te::net::EventLoopThread& thread) {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds{10};
    while (thread.QueueIfRunning([]() {})) {
        if (std::chrono::steady_clock::now() >= deadline) {
            std::fprintf(
                stderr,
                "event_loop_executor_test timed out waiting for loop exit\n");
            std::_Exit(1);
        }
        std::this_thread::yield();
    }
}

te::coro::Task<int> SwitchToExecutor(
    te::rpc::EventLoopExecutor& executor) {
    co_await te::coro::SwitchTo(executor);
    co_return te::net::current_thread::Tid();
}

bool TestSwitchToLandsOnLoopThread() {
    te::net::EventLoopThread thread;
    te::net::EventLoop* loop = thread.StartLoop();
    te::rpc::EventLoopExecutor executor(loop);

    std::atomic<int> loop_tid{0};
    Event ready;
    executor.Post([&]() {
        loop_tid.store(
            te::net::current_thread::Tid(), std::memory_order_release);
        ready.Signal();
    });
    ready.Wait();

    const int resumed_tid =
        te::coro::SyncWait(SwitchToExecutor(executor));
    executor.ShutdownAndQuit();
    return Check(
               resumed_tid == loop_tid.load(std::memory_order_acquire),
               "SwitchTo did not resume on the EventLoop thread") &&
           Check(
               resumed_tid != te::net::current_thread::Tid(),
               "SwitchTo resumed on the caller thread");
}

bool TestStoppedExecutorRejectsPosting() {
    te::net::EventLoopThread thread;
    te::rpc::EventLoopExecutor executor(thread.StartLoop());
    executor.ShutdownAndQuit();

    executor.Post({});
    std::atomic<int> empty_drop{0};
    const bool empty_task_accepted = executor.TryPost(
        std::function<void()>{},
        [&]() {
            empty_drop.fetch_add(1, std::memory_order_relaxed);
        });

    bool threw_rpc_error = false;
    try {
        executor.Post([]() {});
    } catch (const te::rpc::RpcError& error) {
        threw_rpc_error =
            error.status() == te::rpc::RpcStatus::kLoopStopped;
    }

    constexpr bool kTaskShouldNotRun = false;
    std::atomic<bool> ran{kTaskShouldNotRun};
    std::atomic<int> dropped{0};
    const bool accepted = executor.TryPost(
        [&]() { ran.store(true, std::memory_order_relaxed); },
        [&]() { dropped.fetch_add(1, std::memory_order_relaxed); });

    return Check(
               empty_task_accepted,
               "empty TryPost was rejected on a stopped executor") &&
           Check(
               empty_drop.load(std::memory_order_relaxed) == 0,
               "empty TryPost invoked on_drop") &&
           Check(threw_rpc_error, "stopped Post did not throw kLoopStopped") &&
           Check(!accepted, "stopped TryPost returned true") &&
           Check(
               !ran.load(std::memory_order_relaxed),
               "stopped TryPost executed its task") &&
           Check(
               dropped.load(std::memory_order_relaxed) == 1,
               "stopped TryPost did not invoke on_drop exactly once");
}

bool TestDroppedQueuedTaskInvokesDropGuard() {
    std::atomic<int> ran{0};
    std::atomic<int> dropped{0};
    std::atomic<bool> accepted{false};
    Event scheduled;

    {
        te::net::EventLoopThread thread;
        te::net::EventLoop* loop = thread.StartLoop();
        te::rpc::EventLoopExecutor executor(loop);

        const bool first_accepted = executor.TryPost(
            [&]() {
                loop->Quit();
                accepted.store(
                    executor.TryPost(
                        [&]() {
                            ran.fetch_add(1, std::memory_order_relaxed);
                        },
                        [&]() {
                            dropped.fetch_add(1, std::memory_order_relaxed);
                        }),
                    std::memory_order_release);
                scheduled.Signal();
            });
        if (!first_accepted) {
            return false;
        }
        scheduled.Wait();
        executor.Invalidate();
    }

    return Check(
               accepted.load(std::memory_order_acquire),
               "second TryPost was rejected while the loop was alive") &&
           Check(
               ran.load(std::memory_order_relaxed) == 0,
               "task queued after Quit unexpectedly ran") &&
           Check(
               dropped.load(std::memory_order_relaxed) == 1,
               "dropped queued task did not invoke on_drop exactly once");
}

bool TestShutdownDrainsQueuedTasks() {
    constexpr int kTaskCount = 128;
    std::atomic<int> ran{0};
    std::atomic<int> dropped{0};
    Event drained;
    {
        te::net::EventLoopThread thread;
        te::rpc::EventLoopExecutor executor(thread.StartLoop());

        for (int i = 0; i < kTaskCount; ++i) {
            if (!executor.TryPost(
                    [&]() {
                        ran.fetch_add(1, std::memory_order_relaxed);
                    },
                    [&]() {
                        dropped.fetch_add(1, std::memory_order_relaxed);
                    })) {
                return false;
            }
        }
        if (!executor.TryPost([&]() { drained.Signal(); })) {
            return false;
        }
        executor.ShutdownAndQuit();

        bool post_rejected = false;
        try {
            executor.Post([]() {});
        } catch (const te::rpc::RpcError& error) {
            post_rejected =
                error.status() == te::rpc::RpcStatus::kLoopStopped;
        }
        const bool try_post_rejected =
            !executor.TryPost(
                []() {},
                [&]() {
                    dropped.fetch_add(10000, std::memory_order_relaxed);
                });
        if (!post_rejected || !try_post_rejected) {
            return false;
        }
        WaitForTest(drained, "shutdown did not drain queued tasks");
        WaitForLoopExit(thread);
    }

    return Check(
               ran.load(std::memory_order_relaxed) == kTaskCount,
               "shutdown did not drain tasks queued before it") &&
           Check(
               dropped.load(std::memory_order_relaxed) == 10000,
               "pre-shutdown tasks were dropped or stopped task ran");
}

struct SleepObservation {
    int before_tid{0};
    int after_tid{0};
    std::chrono::steady_clock::duration elapsed{};
    bool cancelled{false};
    bool unexpected_exception{false};
};

te::coro::Task<SleepObservation> ObserveNormalSleep(
    te::rpc::EventLoopExecutor& executor,
    std::chrono::milliseconds duration) {
    co_await te::coro::SwitchTo(executor);

    SleepObservation observation;
    observation.before_tid = te::net::current_thread::Tid();
    const auto started_at = std::chrono::steady_clock::now();
    co_await te::rpc::AsyncSleep(executor, duration);
    observation.elapsed =
        std::chrono::steady_clock::now() - started_at;
    observation.after_tid = te::net::current_thread::Tid();
    co_return observation;
}

bool TestAsyncSleepCompletesNormally() {
    te::net::EventLoopThread thread;
    te::rpc::EventLoopExecutor executor(thread.StartLoop());
    constexpr std::chrono::milliseconds kDelay{30};

    const SleepObservation observation =
        te::coro::SyncWait(ObserveNormalSleep(executor, kDelay));
    const SleepObservation zero_observation =
        te::coro::SyncWait(ObserveNormalSleep(
            executor, std::chrono::milliseconds::zero()));
    const SleepObservation negative_observation =
        te::coro::SyncWait(ObserveNormalSleep(
            executor, std::chrono::milliseconds{-10}));
    executor.ShutdownAndQuit();

    return Check(
               observation.before_tid == observation.after_tid,
               "normal sleep resumed on a different thread") &&
           Check(
               observation.elapsed >= kDelay,
               "normal sleep completed before the requested duration") &&
           Check(
               zero_observation.before_tid ==
                   zero_observation.after_tid,
               "zero-duration sleep resumed off the EventLoop thread") &&
           Check(
               negative_observation.before_tid ==
                   negative_observation.after_tid,
               "negative-duration sleep resumed off the EventLoop thread");
}

te::coro::Task<SleepObservation> ObserveCancelledSleep(
    te::rpc::EventLoopExecutor& executor,
    std::chrono::milliseconds duration,
    std::stop_token stop_token,
    Event& entered) {
    co_await te::coro::SwitchTo(executor);

    SleepObservation observation;
    observation.before_tid = te::net::current_thread::Tid();
    const auto started_at = std::chrono::steady_clock::now();
    entered.Signal();
    try {
        co_await te::rpc::AsyncSleep(
            executor, duration, std::move(stop_token));
    } catch (const te::coro::OperationCancelled&) {
        observation.cancelled = true;
    } catch (...) {
        observation.unexpected_exception = true;
    }
    observation.elapsed =
        std::chrono::steady_clock::now() - started_at;
    observation.after_tid = te::net::current_thread::Tid();
    co_return observation;
}

bool TestAsyncSleepExternalCancellation() {
    te::net::EventLoopThread thread;
    te::rpc::EventLoopExecutor executor(thread.StartLoop());
    std::stop_source source;
    Event entered;
    Event timer_armed;
    SleepObservation observation;

    std::thread waiter([&]() {
        observation = te::coro::SyncWait(ObserveCancelledSleep(
            executor,
            std::chrono::seconds{5},
            source.get_token(),
            entered));
    });
    entered.Wait();

    const bool probe_accepted =
        executor.TryPost([&]() { timer_armed.Signal(); });
    if (!probe_accepted) {
        source.request_stop();
        waiter.join();
        return false;
    }
    timer_armed.Wait();
    (void)source.request_stop();
    waiter.join();
    executor.ShutdownAndQuit();

    return Check(observation.cancelled, "sleep was not cancelled") &&
           Check(
               !observation.unexpected_exception,
               "cancelled sleep threw an unexpected exception") &&
           Check(
               observation.before_tid == observation.after_tid,
               "cancelled sleep resumed off the original loop thread") &&
           Check(
               observation.elapsed < std::chrono::seconds{1},
               "cancelled sleep waited for the timer");
}

te::coro::Task<SleepObservation> ObservePreCancelledSleep(
    te::rpc::EventLoopExecutor& executor,
    std::stop_token stop_token) {
    co_await te::coro::SwitchTo(executor);

    SleepObservation observation;
    observation.before_tid = te::net::current_thread::Tid();
    const auto started_at = std::chrono::steady_clock::now();
    try {
        co_await te::rpc::AsyncSleep(
            executor, std::chrono::seconds{5}, std::move(stop_token));
    } catch (const te::coro::OperationCancelled&) {
        observation.cancelled = true;
    } catch (...) {
        observation.unexpected_exception = true;
    }
    observation.elapsed =
        std::chrono::steady_clock::now() - started_at;
    observation.after_tid = te::net::current_thread::Tid();
    co_return observation;
}

bool TestAsyncSleepPreCancelled() {
    te::net::EventLoopThread thread;
    te::rpc::EventLoopExecutor executor(thread.StartLoop());
    std::stop_source source;
    (void)source.request_stop();

    const SleepObservation observation =
        te::coro::SyncWait(ObservePreCancelledSleep(
            executor, source.get_token()));
    executor.ShutdownAndQuit();

    return Check(observation.cancelled, "pre-cancelled sleep did not fail") &&
           Check(
               !observation.unexpected_exception,
               "pre-cancelled sleep threw an unexpected exception") &&
           Check(
               observation.elapsed < std::chrono::seconds{1},
               "pre-cancelled sleep waited for its timer");
}

te::coro::Task<te::rpc::RpcStatus> ObserveStoppedSleep(
    te::rpc::EventLoopExecutor& executor) {
    try {
        co_await te::rpc::AsyncSleep(
            executor, std::chrono::seconds{1});
    } catch (const te::rpc::RpcError& error) {
        co_return error.status();
    }
    co_return te::rpc::RpcStatus::kOk;
}

bool TestAsyncSleepRejectsStoppedExecutor() {
    te::net::EventLoopThread thread;
    te::rpc::EventLoopExecutor executor(thread.StartLoop());
    executor.ShutdownAndQuit();

    const te::rpc::RpcStatus status =
        te::coro::SyncWait(ObserveStoppedSleep(executor));
    return Check(
        status == te::rpc::RpcStatus::kLoopStopped,
        "sleep on a stopped executor did not throw kLoopStopped");
}

struct StopSleepObservation {
    std::chrono::steady_clock::duration elapsed{};
    te::rpc::RpcStatus status{te::rpc::RpcStatus::kOk};
    bool cancelled{false};
    bool unexpected_exception{false};
};

te::coro::Task<StopSleepObservation> ObserveSleepUntilStopped(
    te::rpc::EventLoopExecutor& executor,
    std::chrono::milliseconds duration,
    Event& entered) {
    co_await te::coro::SwitchTo(executor);

    StopSleepObservation observation;
    const auto started_at = std::chrono::steady_clock::now();
    entered.Signal();
    try {
        co_await te::rpc::AsyncSleep(executor, duration);
    } catch (const te::coro::OperationCancelled&) {
        observation.cancelled = true;
    } catch (const te::rpc::RpcError& error) {
        observation.status = error.status();
    } catch (...) {
        observation.unexpected_exception = true;
    }
    observation.elapsed =
        std::chrono::steady_clock::now() - started_at;
    co_return observation;
}

bool TestAsyncSleepStopsBeforeExpiration() {
    for (const bool shutdown : {true, false}) {
        TestDeadline deadline{
            shutdown ? "AsyncSleep shutdown"
                     : "AsyncSleep invalidation"};
        std::unique_ptr<te::rpc::EventLoopExecutor> executor;
        std::unique_ptr<te::net::EventLoopThread> thread =
            std::make_unique<te::net::EventLoopThread>();
        executor = std::make_unique<te::rpc::EventLoopExecutor>(
            thread->StartLoop());

        Event entered;
        Event timer_armed;
        Event completed;
        StopSleepObservation observation;
        std::thread waiter([&]() {
            observation = te::coro::SyncWait(
                ObserveSleepUntilStopped(
                    *executor,
                    std::chrono::seconds{5},
                    entered));
            completed.Signal();
        });

        WaitForTest(entered, "sleep coroutine did not enter AsyncSleep");
        const bool probe_accepted =
            executor->TryPost([&]() { timer_armed.Signal(); });
        WaitForTest(timer_armed, "sleep timer was not armed");

        if (shutdown) {
            executor->ShutdownAndQuit();
        } else {
            executor->Invalidate();
        }
        thread.reset();
        WaitForTest(
            completed, "long sleep did not finish after loop shutdown");
        waiter.join();
        executor.reset();

        if (!probe_accepted ||
            !Check(
                observation.status ==
                    te::rpc::RpcStatus::kLoopStopped,
                "shutdown sleep did not throw kLoopStopped") ||
            !Check(
                !observation.cancelled &&
                    !observation.unexpected_exception,
                "shutdown sleep threw an unexpected exception") ||
            !Check(
                observation.elapsed < std::chrono::seconds{1},
                "shutdown sleep waited for its timer")) {
            return false;
        }
    }
    return true;
}

enum class SleepOutcome {
    kNormal,
    kCancelled,
    kLoopStopped,
    kUnexpected,
};

te::coro::Task<SleepOutcome> ObserveSleepOutcome(
    te::rpc::EventLoopExecutor& executor,
    std::chrono::milliseconds duration,
    std::stop_token stop_token,
    Event& entered) {
    try {
        co_await te::coro::SwitchTo(executor);
        entered.Signal();
        co_await te::rpc::AsyncSleep(
            executor, duration, std::move(stop_token));
        co_return SleepOutcome::kNormal;
    } catch (const te::coro::OperationCancelled&) {
        co_return SleepOutcome::kCancelled;
    } catch (const te::rpc::RpcError& error) {
        if (error.status() == te::rpc::RpcStatus::kLoopStopped) {
            co_return SleepOutcome::kLoopStopped;
        }
    } catch (...) {
    }
    co_return SleepOutcome::kUnexpected;
}

te::coro::Task<SleepOutcome> ObserveSleepOutcomeOffLoop(
    te::rpc::EventLoopExecutor& executor,
    std::chrono::milliseconds duration,
    Event& entered) {
    try {
        entered.Signal();
        co_await te::rpc::AsyncSleep(executor, duration);
        co_return SleepOutcome::kNormal;
    } catch (const te::coro::OperationCancelled&) {
        co_return SleepOutcome::kCancelled;
    } catch (const te::rpc::RpcError& error) {
        if (error.status() == te::rpc::RpcStatus::kLoopStopped) {
            co_return SleepOutcome::kLoopStopped;
        }
    } catch (...) {
    }
    co_return SleepOutcome::kUnexpected;
}

bool TestNonPositiveSleepIsDroppedWithLoop() {
    TestDeadline deadline{"zero-duration sleep drop"};
    Event entered;
    Event blocker_started;
    Event release_blocker;
    std::atomic<SleepOutcome> outcome{SleepOutcome::kUnexpected};
    std::chrono::steady_clock::duration elapsed{};

    te::net::EventLoopThread thread;
    te::net::EventLoop* loop = thread.StartLoop();
    te::rpc::EventLoopExecutor executor(loop);
    if (!executor.TryPost([&]() {
            blocker_started.Signal();
            release_blocker.Wait();
        })) {
        return false;
    }
    WaitForTest(blocker_started, "loop blocker did not start");

    std::thread waiter([&]() {
        const auto started_at = std::chrono::steady_clock::now();
        outcome.store(
            te::coro::SyncWait(ObserveSleepOutcomeOffLoop(
                executor,
                std::chrono::milliseconds::zero(),
                entered)),
            std::memory_order_release);
        elapsed = std::chrono::steady_clock::now() - started_at;
    });

    WaitForTest(entered, "zero-duration sleep coroutine did not start");
    const auto deadline_at =
        std::chrono::steady_clock::now() + std::chrono::seconds{10};
    while (loop->QueueSize() == 0) {
        if (std::chrono::steady_clock::now() >= deadline_at) {
            std::fprintf(
                stderr,
                "event_loop_executor_test timed out waiting for sleep post\n");
            std::_Exit(1);
        }
        std::this_thread::yield();
    }

    executor.Invalidate();
    loop->Quit();
    release_blocker.Signal();
    waiter.join();

    return Check(
               outcome.load(std::memory_order_acquire) ==
                   SleepOutcome::kLoopStopped,
               "dropped zero-duration sleep did not throw kLoopStopped") &&
           Check(
               elapsed < std::chrono::seconds{1},
               "dropped zero-duration sleep did not finish promptly");
}

bool TestConcurrentAsyncSleepCancellationAndShutdown() {
    TestDeadline deadline{"concurrent AsyncSleep shutdown"};
    constexpr std::size_t kWaiterCount = 8;

    te::net::EventLoopThread thread;
    te::rpc::EventLoopExecutor executor(thread.StartLoop());
    std::stop_source source;
    std::array<Event, kWaiterCount> entered;
    std::atomic<int> normal{0};
    std::atomic<int> cancelled{0};
    std::atomic<int> loop_stopped{0};
    std::atomic<int> unexpected{0};

    std::vector<std::thread> waiters;
    waiters.reserve(kWaiterCount);
    for (std::size_t i = 0; i < kWaiterCount; ++i) {
        waiters.emplace_back([&, i]() {
            const SleepOutcome outcome = te::coro::SyncWait(
                ObserveSleepOutcome(
                    executor,
                    std::chrono::seconds{5},
                    source.get_token(),
                    entered[i]));
            switch (outcome) {
            case SleepOutcome::kNormal:
                normal.fetch_add(1, std::memory_order_relaxed);
                break;
            case SleepOutcome::kCancelled:
                cancelled.fetch_add(1, std::memory_order_relaxed);
                break;
            case SleepOutcome::kLoopStopped:
                loop_stopped.fetch_add(1, std::memory_order_relaxed);
                break;
            case SleepOutcome::kUnexpected:
                unexpected.fetch_add(1, std::memory_order_relaxed);
                break;
            }
        });
    }

    for (auto& event : entered) {
        WaitForTest(event, "concurrent sleep coroutine did not start");
    }
    Event timers_armed;
    const bool probe_accepted =
        executor.TryPost([&]() { timers_armed.Signal(); });
    WaitForTest(timers_armed, "concurrent sleep timers were not armed");

    constexpr std::size_t kStopperCount = 4;
    std::atomic<int> ready{0};
    std::atomic<bool> start{false};
    std::vector<std::thread> stoppers;
    stoppers.reserve(kStopperCount);
    for (std::size_t i = 0; i < kStopperCount; ++i) {
        stoppers.emplace_back([&]() {
            ready.fetch_add(1, std::memory_order_release);
            while (!start.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            (void)source.request_stop();
        });
    }
    while (ready.load(std::memory_order_acquire) !=
           static_cast<int>(kStopperCount)) {
        std::this_thread::yield();
    }

    start.store(true, std::memory_order_release);
    executor.ShutdownAndQuit();
    for (auto& stopper : stoppers) {
        stopper.join();
    }
    for (auto& waiter : waiters) {
        waiter.join();
    }
    WaitForLoopExit(thread);

    const int completed =
        normal.load(std::memory_order_relaxed) +
        cancelled.load(std::memory_order_relaxed) +
        loop_stopped.load(std::memory_order_relaxed) +
        unexpected.load(std::memory_order_relaxed);
    return Check(probe_accepted, "concurrent sleep probe was rejected") &&
           Check(
               unexpected.load(std::memory_order_relaxed) == 0,
               "concurrent sleep threw an unexpected exception") &&
           Check(
               completed == static_cast<int>(kWaiterCount),
               "concurrent sleep waiter did not complete");
}

bool TestDropGuardExceptionHandling() {
    std::atomic<bool> ran{false};
    std::atomic<int> dropped{0};
    bool task_exception_propagated = false;
    {
        te::net::EventLoop loop;
        te::rpc::EventLoopExecutor executor(&loop);
        const bool accepted = executor.TryPost(
            [&]() {
                ran.store(true, std::memory_order_relaxed);
                throw std::runtime_error("expected task failure");
            },
            [&]() {
                dropped.fetch_add(1, std::memory_order_relaxed);
            });
        if (!accepted) {
            return false;
        }
        try {
            loop.LoopOnce(0);
        } catch (const std::runtime_error&) {
            task_exception_propagated = true;
        }
    }

    bool drop_exception_propagated = false;
    bool drop_task_accepted = true;
    {
        te::net::EventLoop loop;
        te::rpc::EventLoopExecutor executor(&loop);
        executor.Invalidate();
        try {
            drop_task_accepted = executor.TryPost(
                []() {}, []() {
                    throw std::runtime_error("expected drop failure");
                });
        } catch (...) {
            drop_exception_propagated = true;
        }
    }

    return Check(
               task_exception_propagated,
               "DropGuard task exception was not propagated") &&
           Check(
               ran.load(std::memory_order_relaxed) &&
                   dropped.load(std::memory_order_relaxed) == 0,
               "DropGuard invoked on_drop after its task threw") &&
           Check(
               !drop_task_accepted &&
                   !drop_exception_propagated,
               "DropGuard did not contain its on_drop exception");
}

bool TestShutdownAndQuitReentrantAndConcurrent() {
    TestDeadline deadline{"duplicate ShutdownAndQuit"};
    Event reentrant_completed;
    {
        te::net::EventLoopThread thread;
        te::rpc::EventLoopExecutor executor(thread.StartLoop());
        const bool accepted = executor.TryPost([&]() {
            executor.ShutdownAndQuit();
            executor.ShutdownAndQuit();
            reentrant_completed.Signal();
        });
        if (!accepted) {
            return false;
        }
        WaitForTest(
            reentrant_completed,
            "re-entrant ShutdownAndQuit did not return");
        WaitForLoopExit(thread);
    }

    {
        te::net::EventLoopThread thread;
        te::rpc::EventLoopExecutor executor(thread.StartLoop());
        constexpr int kCallerCount = 8;
        std::atomic<int> ready{0};
        std::atomic<bool> start{false};
        std::vector<std::thread> callers;
        callers.reserve(kCallerCount);
        for (int i = 0; i < kCallerCount; ++i) {
            callers.emplace_back([&]() {
                ready.fetch_add(1, std::memory_order_release);
                while (!start.load(std::memory_order_acquire)) {
                    std::this_thread::yield();
                }
                executor.ShutdownAndQuit();
            });
        }
        while (ready.load(std::memory_order_acquire) != kCallerCount) {
            std::this_thread::yield();
        }
        start.store(true, std::memory_order_release);
        for (auto& caller : callers) {
            caller.join();
        }
        WaitForLoopExit(thread);
    }
    return true;
}

bool TestConcurrentPostingAndShutdown() {
    constexpr int kPosterCount = 4;
    constexpr int kIterations = 2000;
    constexpr int kTotalAttempts = kPosterCount * kIterations;

    std::atomic<int> post_ran{0};
    std::atomic<int> post_accepted{0};
    std::atomic<int> post_rejected{0};
    std::atomic<int> try_ran{0};
    std::atomic<int> try_dropped{0};
    std::atomic<int> try_accepted{0};
    std::atomic<int> try_rejected{0};
    std::atomic<int> unexpected_error{0};
    std::atomic<bool> sentinel_accepted{false};
    Event drained;

    {
        te::net::EventLoopThread thread;
        te::rpc::EventLoopExecutor executor(thread.StartLoop());
        std::atomic<int> ready{0};
        std::atomic<bool> start{false};
        std::atomic<int> attempts{0};
        std::vector<std::thread> posters;
        posters.reserve(kPosterCount);

        for (int i = 0; i < kPosterCount; ++i) {
            posters.emplace_back([&]() {
                ready.fetch_add(1, std::memory_order_release);
                while (!start.load(std::memory_order_acquire)) {
                    std::this_thread::yield();
                }

                for (int j = 0; j < kIterations; ++j) {
                    attempts.fetch_add(1, std::memory_order_relaxed);
                    try {
                        executor.Post([&]() {
                            post_ran.fetch_add(1, std::memory_order_relaxed);
                        });
                        post_accepted.fetch_add(1, std::memory_order_relaxed);
                    } catch (const te::rpc::RpcError& error) {
                        if (error.status() ==
                            te::rpc::RpcStatus::kLoopStopped) {
                            post_rejected.fetch_add(
                                1, std::memory_order_relaxed);
                        } else {
                            unexpected_error.fetch_add(
                                1, std::memory_order_relaxed);
                        }
                    } catch (...) {
                        unexpected_error.fetch_add(
                            1, std::memory_order_relaxed);
                    }

                    const bool accepted = executor.TryPost(
                        [&]() {
                            try_ran.fetch_add(1, std::memory_order_relaxed);
                        },
                        [&]() {
                            try_dropped.fetch_add(
                                1, std::memory_order_relaxed);
                        });
                    if (accepted) {
                        try_accepted.fetch_add(1, std::memory_order_relaxed);
                    } else {
                        try_rejected.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            });
        }

        while (ready.load(std::memory_order_acquire) != kPosterCount) {
            std::this_thread::yield();
        }
        start.store(true, std::memory_order_release);
        while (attempts.load(std::memory_order_relaxed) <
               kTotalAttempts / 8) {
            std::this_thread::yield();
        }
        sentinel_accepted.store(
            executor.TryPost([&]() { drained.Signal(); }),
            std::memory_order_release);
        executor.ShutdownAndQuit();

        for (auto& poster : posters) {
            poster.join();
        }
        WaitForLoopExit(thread);
        WaitForTest(drained, "shutdown dropped its final queued marker");
    }

    const bool result = Check(
               sentinel_accepted.load(std::memory_order_acquire),
               "shutdown sentinel was rejected before shutdown") &&
           Check(
               unexpected_error.load(std::memory_order_relaxed) == 0,
               "concurrent posting threw an unexpected exception") &&
           Check(
               post_accepted.load(std::memory_order_relaxed) ==
                       post_ran.load(std::memory_order_relaxed) &&
                   post_accepted.load(std::memory_order_relaxed) +
                           post_rejected.load(std::memory_order_relaxed) ==
                       kTotalAttempts,
               "Post accounting mismatch") &&
           Check(
               try_dropped.load(std::memory_order_relaxed) >=
                       try_rejected.load(std::memory_order_relaxed) &&
                   try_accepted.load(std::memory_order_relaxed) ==
                       try_ran.load(std::memory_order_relaxed) +
                           try_dropped.load(std::memory_order_relaxed) -
                           try_rejected.load(std::memory_order_relaxed) &&
                   try_accepted.load(std::memory_order_relaxed) +
                           try_rejected.load(std::memory_order_relaxed) ==
                       kTotalAttempts,
               "TryPost accounting mismatch");
    if (!result) {
        std::fprintf(
            stderr,
            "counts: post accepted=%d ran=%d rejected=%d; "
            "try accepted=%d ran=%d dropped=%d rejected=%d\n",
            post_accepted.load(std::memory_order_relaxed),
            post_ran.load(std::memory_order_relaxed),
            post_rejected.load(std::memory_order_relaxed),
            try_accepted.load(std::memory_order_relaxed),
            try_ran.load(std::memory_order_relaxed),
            try_dropped.load(std::memory_order_relaxed),
            try_rejected.load(std::memory_order_relaxed));
    }
    return result;
}

}  // namespace

int main() {
    struct TestCase {
        const char* name;
        bool (*run)();
    };

    const TestCase tests[] = {
        {"SwitchToLandsOnLoopThread", TestSwitchToLandsOnLoopThread},
        {"StoppedExecutorRejectsPosting", TestStoppedExecutorRejectsPosting},
        {"DroppedQueuedTaskInvokesDropGuard", TestDroppedQueuedTaskInvokesDropGuard},
        {"ShutdownDrainsQueuedTasks", TestShutdownDrainsQueuedTasks},
        {"AsyncSleepCompletesNormally", TestAsyncSleepCompletesNormally},
        {"AsyncSleepExternalCancellation", TestAsyncSleepExternalCancellation},
        {"AsyncSleepPreCancelled", TestAsyncSleepPreCancelled},
        {"AsyncSleepRejectsStoppedExecutor", TestAsyncSleepRejectsStoppedExecutor},
        {"AsyncSleepStopsBeforeExpiration", TestAsyncSleepStopsBeforeExpiration},
        {"NonPositiveSleepIsDroppedWithLoop", TestNonPositiveSleepIsDroppedWithLoop},
        {"ConcurrentAsyncSleepCancellationAndShutdown",
         TestConcurrentAsyncSleepCancellationAndShutdown},
        {"DropGuardExceptionHandling", TestDropGuardExceptionHandling},
        {"ShutdownAndQuitReentrantAndConcurrent",
         TestShutdownAndQuitReentrantAndConcurrent},
        {"ConcurrentPostingAndShutdown", TestConcurrentPostingAndShutdown},
    };

    for (const auto& test : tests) {
        if (!test.run()) {
            std::fprintf(stderr, "failed test: %s\n", test.name);
            return 1;
        }
    }
    return 0;
}
