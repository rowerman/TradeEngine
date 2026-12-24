#include "te/coro/cancellation.h"

#include "te/coro/sync_wait.h"
#include "te/coro/task.h"

#include <atomic>
#include <chrono>
#include <coroutine>
#include <cstdio>
#include <exception>
#include <memory>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace {

using te::coro::Callback;
using te::coro::CancellationSource;
using te::coro::FromCancellableCallback;
using te::coro::OperationCancelled;
using te::coro::SyncWait;
using te::coro::Task;
using te::coro::WaitForCancellation;

#define EXPECT_TRUE(cond)                                                     \
    do {                                                                      \
        if (!(cond)) {                                                        \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__,      \
                         #cond);                                              \
            return false;                                                     \
        }                                                                     \
    } while (0)

#define EXPECT_EQ(lhs, rhs) EXPECT_TRUE((lhs) == (rhs))

// Compile-time checks.
static_assert(std::is_base_of_v<std::runtime_error, OperationCancelled>);
static_assert(std::is_default_constructible_v<OperationCancelled>);
static_assert(std::is_constructible_v<OperationCancelled, const char*>);
static_assert(std::is_constructible_v<OperationCancelled, const std::string&>);
static_assert(std::is_default_constructible_v<CancellationSource>);
static_assert(std::is_nothrow_constructible_v<CancellationSource, std::nostopstate_t>);
static_assert(noexcept(std::declval<const CancellationSource&>().Token()));
static_assert(noexcept(std::declval<CancellationSource&>().RequestCancel()));
static_assert(
    noexcept(std::declval<const CancellationSource&>().IsCancellationRequested()));

using DummyCancelAwaiter =
    te::coro::CancellableCallbackAwaiter<int, void (*)(Callback<int>)>;
static_assert(!std::is_copy_constructible_v<DummyCancelAwaiter>);
static_assert(!std::is_copy_assignable_v<DummyCancelAwaiter>);
static_assert(std::is_move_constructible_v<DummyCancelAwaiter>);
static_assert(!std::is_move_assignable_v<DummyCancelAwaiter>);
static_assert(noexcept(std::declval<const DummyCancelAwaiter&>().await_ready()));
static_assert(noexcept(std::declval<DummyCancelAwaiter&>().await_suspend(
    std::declval<std::coroutine_handle<>>())));

struct StartError : std::runtime_error {
    explicit StartError(const char* msg) : std::runtime_error(msg) {}
};

bool TestCancellationSourceBasics() {
    CancellationSource src;
    EXPECT_TRUE(src.StopPossible());
    EXPECT_TRUE(!src.IsCancellationRequested());
    std::stop_token tok = src.Token();
    EXPECT_TRUE(tok.stop_possible());
    EXPECT_TRUE(!tok.stop_requested());

    EXPECT_TRUE(src.RequestCancel());
    EXPECT_TRUE(src.IsCancellationRequested());
    EXPECT_TRUE(tok.stop_requested());
    EXPECT_TRUE(!src.RequestCancel());

    CancellationSource empty(std::nostopstate);
    EXPECT_TRUE(!empty.StopPossible());
    EXPECT_TRUE(!empty.IsCancellationRequested());
    EXPECT_TRUE(!empty.Token().stop_possible());
    EXPECT_TRUE(!empty.RequestCancel());
    return true;
}

bool TestPreCancelledSkipsStartFn() {
    CancellationSource src;
    EXPECT_TRUE(src.RequestCancel());

    bool start_called = false;
    bool caught = false;

    auto task = [&]() -> Task<int> {
        co_return co_await FromCancellableCallback<int>(
            src.Token(), [&](Callback<int> cb) {
                start_called = true;
                cb.SetValue(42);
            });
    };

    try {
        (void)SyncWait(task());
    } catch (const OperationCancelled& e) {
        caught = true;
        EXPECT_EQ(std::string(e.what()), "operation cancelled");
    }

    EXPECT_TRUE(caught);
    EXPECT_TRUE(!start_called);
    return true;
}

bool TestPreCancelledVoidAndRawStopToken() {
    std::stop_source raw_src;
    raw_src.request_stop();

    bool start_called = false;
    bool caught = false;

    auto task = [&]() -> Task<void> {
        co_await FromCancellableCallback<void>(
            raw_src.get_token(), [&](Callback<void> cb) {
                start_called = true;
                cb();
            });
    };

    try {
        SyncWait(task());
    } catch (const OperationCancelled&) {
        caught = true;
    }

    EXPECT_TRUE(caught);
    EXPECT_TRUE(!start_called);
    return true;
}

bool TestNormalCompletionBeforeCancel() {
    CancellationSource src;
    std::atomic<int> resume_count{0};

    auto task = [&]() -> Task<int> {
        int val = co_await FromCancellableCallback<int>(
            src.Token(), [&](Callback<int> cb) {
                cb.SetValue(42);
                // Cancelling after completion must be ignored.
                src.RequestCancel();
            });
        resume_count.fetch_add(1, std::memory_order_relaxed);
        co_return val;
    };

    EXPECT_EQ(SyncWait(task()), 42);
    EXPECT_EQ(resume_count.load(), 1);
    EXPECT_TRUE(src.IsCancellationRequested());
    return true;
}

bool TestAsyncCancelBeforeCompletion() {
    CancellationSource src;
    Callback<int> saved_cb;
    std::atomic<bool> started{false};
    std::atomic<bool> completed_coro{false};
    std::atomic<int> resume_count{0};

    std::thread canceller([&] {
        while (!started.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        src.RequestCancel();
    });

    bool caught = false;
    auto task = [&]() -> Task<int> {
        int v = co_await FromCancellableCallback<int>(
            src.Token(), [&](Callback<int> cb) {
                saved_cb = std::move(cb);
                started.store(true, std::memory_order_release);
            });
        resume_count.fetch_add(1, std::memory_order_relaxed);
        co_return v;
    };

    try {
        (void)SyncWait(task());
    } catch (const OperationCancelled&) {
        caught = true;
        resume_count.fetch_add(1, std::memory_order_relaxed);
    }
    completed_coro.store(true, std::memory_order_release);

    canceller.join();
    // Late callback after cancellation must be safely ignored.
    saved_cb.SetValue(42);

    EXPECT_TRUE(caught);
    EXPECT_EQ(resume_count.load(), 1);
    EXPECT_TRUE(completed_coro.load());
    return true;
}

bool TestDefaultEmptyStopToken() {
    std::stop_token empty_token{};
    EXPECT_TRUE(!empty_token.stop_possible());
    std::thread worker;

    auto task = [&]() -> Task<int> {
        co_return co_await FromCancellableCallback<int>(
            empty_token, [&](Callback<int> cb) {
                worker = std::thread([cb = std::move(cb)]() mutable {
                    cb.SetValue(99);
                });
            });
    };

    EXPECT_EQ(SyncWait(task()), 99);
    worker.join();
    return true;
}

bool TestVoidAndMoveOnlyUniquePtr() {
    // void normal completion with active stop_token.
    {
        CancellationSource src;
        std::thread worker;
        auto task = [&]() -> Task<void> {
            co_await FromCancellableCallback(
                src.Token(), [&](Callback<void> cb) {
                    worker = std::thread([cb = std::move(cb)]() mutable {
                        std::this_thread::sleep_for(
                            std::chrono::milliseconds(2));
                        cb.SetValue();
                    });
                });
        };
        SyncWait(task());
        worker.join();
    }

    // void async cancellation.
    {
        CancellationSource src;
        Callback<void> saved_cb;
        std::atomic<bool> started{false};
        std::thread canceller([&] {
            while (!started.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            src.RequestCancel();
        });
        bool caught = false;
        auto task = [&]() -> Task<void> {
            co_await FromCancellableCallback<void>(
                src.Token(), [&](Callback<void> cb) {
                    saved_cb = std::move(cb);
                    started.store(true, std::memory_order_release);
                });
        };
        try {
            SyncWait(task());
        } catch (const OperationCancelled&) {
            caught = true;
        }
        canceller.join();
        saved_cb.SetValue();
        EXPECT_TRUE(caught);
    }

    // unique_ptr normal completion.
    {
        CancellationSource src;
        std::thread worker;
        auto task = [&]() -> Task<std::unique_ptr<int>> {
            co_return co_await FromCancellableCallback<std::unique_ptr<int>>(
                src.Token(), [&](Callback<std::unique_ptr<int>> cb) {
                    worker = std::thread([cb = std::move(cb)]() mutable {
                        cb.SetValue(std::make_unique<int>(1234));
                    });
                });
        };
        auto ptr = SyncWait(task());
        worker.join();
        EXPECT_TRUE(ptr != nullptr);
        EXPECT_EQ(*ptr, 1234);
    }

    // unique_ptr async cancellation (late unique_ptr dropped cleanly).
    {
        CancellationSource src;
        Callback<std::unique_ptr<int>> saved_cb;
        std::atomic<bool> started{false};
        std::thread canceller([&] {
            while (!started.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            src.RequestCancel();
        });
        bool caught = false;
        auto task = [&]() -> Task<std::unique_ptr<int>> {
            co_return co_await FromCancellableCallback<std::unique_ptr<int>>(
                src.Token(), [&](Callback<std::unique_ptr<int>> cb) {
                    saved_cb = std::move(cb);
                    started.store(true, std::memory_order_release);
                });
        };
        try {
            (void)SyncWait(task());
        } catch (const OperationCancelled&) {
            caught = true;
        }
        canceller.join();
        saved_cb.SetValue(std::make_unique<int>(5678));
        EXPECT_TRUE(caught);
    }

    return true;
}

bool TestSpecialResultTypes() {
    // std::exception_ptr as normal value.
    {
        CancellationSource src;
        auto task = [&]() -> Task<std::exception_ptr> {
            co_return co_await FromCancellableCallback<std::exception_ptr>(
                src.Token(), [](Callback<std::exception_ptr> cb) {
                    cb.SetValue(
                        std::make_exception_ptr(StartError("value ex")));
                });
        };
        std::exception_ptr res = SyncWait(task());
        EXPECT_TRUE(res != nullptr);
        bool matched = false;
        try {
            std::rethrow_exception(res);
        } catch (const StartError& e) {
            matched = std::string(e.what()) == "value ex";
        }
        EXPECT_TRUE(matched);
    }

    // std::monostate as normal value.
    {
        CancellationSource src;
        auto task = [&]() -> Task<std::monostate> {
            co_return co_await FromCancellableCallback<std::monostate>(
                src.Token(), [](Callback<std::monostate> cb) {
                    cb.SetValue(std::monostate{});
                });
        };
        auto res = SyncWait(task());
        (void)res;
    }

    return true;
}

bool TestWaitForCancellation() {
    // Pre-cancelled returns immediately without suspending.
    {
        CancellationSource src;
        src.RequestCancel();
        auto awaiter = WaitForCancellation(src.Token());
        EXPECT_TRUE(awaiter.await_ready());
        auto task = [&]() -> Task<void> {
            co_await WaitForCancellation(src.Token());
        };
        SyncWait(task());
    }

    // Asynchronous cancellation wakes awaiting coroutine.
    {
        CancellationSource src;
        std::atomic<bool> resumed{false};
        std::thread canceller([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            src.RequestCancel();
        });
        auto task = [&]() -> Task<void> {
            co_await WaitForCancellation(src.Token());
            resumed.store(true, std::memory_order_release);
        };
        SyncWait(task());
        canceller.join();
        EXPECT_TRUE(resumed.load());
        EXPECT_TRUE(src.IsCancellationRequested());
    }

    // Stress test rapid WaitForCancellation setup/cancel across threads.
    for (int i = 0; i < 500; ++i) {
        CancellationSource src;
        std::atomic<bool> go{false};
        std::thread canceller([&] {
            while (!go.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            src.RequestCancel();
        });
        auto task = [&]() -> Task<void> {
            go.store(true, std::memory_order_release);
            co_await WaitForCancellation(src.Token());
        };
        SyncWait(task());
        canceller.join();
    }

    return true;
}

bool TestStartFnThrowsRaceWithCancel() {
    // Deterministic throw with uncancelled token.
    {
        CancellationSource src;
        bool caught_start = false;
        auto task = [&]() -> Task<int> {
            co_return co_await FromCancellableCallback<int>(
                src.Token(), [](Callback<int>) -> void {
                    throw StartError("boom");
                });
        };
        try {
            (void)SyncWait(task());
        } catch (const StartError& e) {
            caught_start = std::string(e.what()) == "boom";
        }
        EXPECT_TRUE(caught_start);
    }

    // Concurrent race between start_fn throwing and request_stop().
    int start_wins = 0;
    int cancel_wins = 0;
    for (int i = 0; i < 500; ++i) {
        CancellationSource src;
        std::atomic<bool> start{false};
        std::thread canceller([&] {
            while (!start.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            src.RequestCancel();
        });

        auto task = [&]() -> Task<int> {
            co_return co_await FromCancellableCallback<int>(
                src.Token(), [&](Callback<int>) -> void {
                    start.store(true, std::memory_order_release);
                    throw StartError("start_boom");
                });
        };

        try {
            (void)SyncWait(task());
            std::fprintf(stderr, "FAIL: expected exception on iter %d\n", i);
            canceller.join();
            return false;
        } catch (const OperationCancelled&) {
            ++cancel_wins;
        } catch (const StartError&) {
            ++start_wins;
        }
        canceller.join();
    }
    EXPECT_EQ(start_wins + cancel_wins, 500);
    return true;
}

bool TestConcurrentCancelAndValueRaceStress() {
    constexpr int kIterations = 1000;
    int value_wins = 0;
    int cancel_wins = 0;

    for (int i = 0; i < kIterations; ++i) {
        CancellationSource src;
        std::atomic<bool> go{false};
        std::atomic<int> resume_count{0};
        std::thread completer;
        std::thread canceller;

        auto task = [&]() -> Task<int> {
            int val = co_await FromCancellableCallback<int>(
                src.Token(), [&](Callback<int> cb) {
                    completer = std::thread([&, cb = std::move(cb)]() mutable {
                        while (!go.load(std::memory_order_acquire)) {
                            std::this_thread::yield();
                        }
                        cb.SetValue(i);
                    });
                    canceller = std::thread([&] {
                        while (!go.load(std::memory_order_acquire)) {
                            std::this_thread::yield();
                        }
                        src.RequestCancel();
                    });
                    go.store(true, std::memory_order_release);
                });
            resume_count.fetch_add(1, std::memory_order_relaxed);
            co_return val;
        };

        bool got_value = false;
        int result = -1;
        try {
            result = SyncWait(task());
            got_value = true;
            ++value_wins;
        } catch (const OperationCancelled&) {
            resume_count.fetch_add(1, std::memory_order_relaxed);
            ++cancel_wins;
        }

        if (completer.joinable()) {
            completer.join();
        }
        if (canceller.joinable()) {
            canceller.join();
        }
        if (got_value) {
            EXPECT_EQ(result, i);
        }
        EXPECT_EQ(resume_count.load(), 1);
    }

    EXPECT_EQ(value_wins + cancel_wins, kIterations);
    return true;
}

bool TestConcurrentCancelAndExceptionRaceStress() {
    constexpr int kIterations = 1000;
    int ex_wins = 0;
    int cancel_wins = 0;

    for (int i = 0; i < kIterations; ++i) {
        CancellationSource src;
        std::atomic<bool> go{false};
        std::atomic<int> resume_count{0};
        std::thread completer;
        std::thread canceller;

        auto task = [&]() -> Task<int> {
            int val = co_await FromCancellableCallback<int>(
                src.Token(), [&](Callback<int> cb) {
                    completer = std::thread([&, cb = std::move(cb)]() mutable {
                        while (!go.load(std::memory_order_acquire)) {
                            std::this_thread::yield();
                        }
                        cb.SetException(
                            std::make_exception_ptr(StartError("cb_err")));
                    });
                    canceller = std::thread([&] {
                        while (!go.load(std::memory_order_acquire)) {
                            std::this_thread::yield();
                        }
                        src.RequestCancel();
                    });
                    go.store(true, std::memory_order_release);
                });
            resume_count.fetch_add(1, std::memory_order_relaxed);
            co_return val;
        };

        try {
            (void)SyncWait(task());
            std::fprintf(stderr, "FAIL: expected exception on iter %d\n", i);
            if (completer.joinable()) {
                completer.join();
            }
            if (canceller.joinable()) {
                canceller.join();
            }
            return false;
        } catch (const OperationCancelled&) {
            resume_count.fetch_add(1, std::memory_order_relaxed);
            ++cancel_wins;
        } catch (const StartError&) {
            resume_count.fetch_add(1, std::memory_order_relaxed);
            ++ex_wins;
        }

        if (completer.joinable()) {
            completer.join();
        }
        if (canceller.joinable()) {
            canceller.join();
        }
        EXPECT_EQ(resume_count.load(), 1);
    }

    EXPECT_EQ(ex_wins + cancel_wins, kIterations);
    return true;
}

bool TestConcurrentCancelDuringRegistration() {
    // Tightly race `request_stop()` against `stop_callback` construction inside
    // `await_suspend` to exercise synchronous stop_callback invocation and
    // zero-leak cleanup under ASan/TSan.
    for (int i = 0; i < 1000; ++i) {
        CancellationSource src;
        std::atomic<bool> start_cancel{false};
        std::atomic<bool> cb_called{false};

        std::thread canceller([&] {
            while (!start_cancel.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            src.RequestCancel();
        });

        auto task = [&]() -> Task<int> {
            start_cancel.store(true, std::memory_order_release);
            co_return co_await FromCancellableCallback<int>(
                src.Token(), [&](Callback<int> cb) {
                    cb_called.store(true, std::memory_order_release);
                    cb.SetValue(7);
                });
        };

        bool got_value = false;
        int val = -1;
        try {
            val = SyncWait(task());
            got_value = true;
        } catch (const OperationCancelled&) {
            // Valid whether start_fn ran or was skipped.
        }
        canceller.join();
        if (got_value) {
            EXPECT_EQ(val, 7);
            EXPECT_TRUE(cb_called.load());
        }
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
        {"CancellationSourceBasics", TestCancellationSourceBasics},
        {"PreCancelledSkipsStartFn", TestPreCancelledSkipsStartFn},
        {"PreCancelledVoidAndRawStopToken",
         TestPreCancelledVoidAndRawStopToken},
        {"NormalCompletionBeforeCancel", TestNormalCompletionBeforeCancel},
        {"AsyncCancelBeforeCompletion", TestAsyncCancelBeforeCompletion},
        {"DefaultEmptyStopToken", TestDefaultEmptyStopToken},
        {"VoidAndMoveOnlyUniquePtr", TestVoidAndMoveOnlyUniquePtr},
        {"SpecialResultTypes", TestSpecialResultTypes},
        {"WaitForCancellation", TestWaitForCancellation},
        {"StartFnThrowsRaceWithCancel", TestStartFnThrowsRaceWithCancel},
        {"ConcurrentCancelAndValueRaceStress",
         TestConcurrentCancelAndValueRaceStress},
        {"ConcurrentCancelAndExceptionRaceStress",
         TestConcurrentCancelAndExceptionRaceStress},
        {"ConcurrentCancelDuringRegistration",
         TestConcurrentCancelDuringRegistration},
    };

    for (const auto& t : tests) {
        if (!t.fn()) {
            std::fprintf(stderr, "FAILED: %s\n", t.name);
            return 1;
        }
    }

    std::printf("ALL %zu cancellation tests PASSED\n",
                sizeof(tests) / sizeof(tests[0]));
    return 0;
}
