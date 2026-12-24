#include "te/coro/callback_awaiter.h"

#include "te/coro/sync_wait.h"
#include "te/coro/task.h"

#include <atomic>
#include <chrono>
#include <coroutine>
#include <cstdio>
#include <exception>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace {

using te::coro::Callback;
using te::coro::FromCallback;
using te::coro::SyncWait;
using te::coro::Task;

#define EXPECT_TRUE(cond)                                                     \
    do {                                                                      \
        if (!(cond)) {                                                        \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__,      \
                         #cond);                                              \
            return false;                                                     \
        }                                                                     \
    } while (0)

#define EXPECT_EQ(lhs, rhs) EXPECT_TRUE((lhs) == (rhs))

// Compile-time checks for Callback and CallbackAwaiter contracts.
static_assert(std::is_copy_constructible_v<Callback<int>>);
static_assert(std::is_move_constructible_v<Callback<int>>);
static_assert(std::is_copy_constructible_v<Callback<std::unique_ptr<int>>>);
static_assert(std::is_copy_constructible_v<Callback<void>>);
static_assert(noexcept(std::declval<const Callback<int>&>().SetValue(1)));
static_assert(noexcept(std::declval<const Callback<int>&>()(1)));
static_assert(noexcept(std::declval<const Callback<int>&>().SetException(
    std::declval<std::exception_ptr>())));
static_assert(noexcept(std::declval<const Callback<void>&>().SetValue()));
static_assert(noexcept(std::declval<const Callback<void>&>()()));
static_assert(noexcept(std::declval<const Callback<void>&>().SetException(
    std::declval<std::exception_ptr>())));

using DummyAwaiter = te::coro::CallbackAwaiter<int, void (*)(Callback<int>)>;
static_assert(noexcept(std::declval<const DummyAwaiter&>().await_ready()));
static_assert(noexcept(std::declval<DummyAwaiter&>().await_suspend(
    std::declval<std::coroutine_handle<>>())));

struct CustomError : std::runtime_error {
    int code;
    CustomError(const std::string& msg, int c)
        : std::runtime_error(msg), code(c) {}
};

struct NonCopyable {
    static inline std::atomic<int> copy_count{0};
    int value = 0;

    explicit NonCopyable(int v) : value(v) {}
    NonCopyable(const NonCopyable&) {
        ++copy_count;
        throw std::logic_error("Unexpected copy");
    }
    NonCopyable& operator=(const NonCopyable&) {
        ++copy_count;
        throw std::logic_error("Unexpected copy");
    }
    NonCopyable(NonCopyable&&) = default;
    NonCopyable& operator=(NonCopyable&&) = default;
};

struct NonDefaultConstructible {
    int value;
    explicit NonDefaultConstructible(int v) : value(v) {}
};

struct ThrowOnMove {
    int moves_before_throw;
    explicit ThrowOnMove(int n) : moves_before_throw(n) {}
    ThrowOnMove(const ThrowOnMove&) = delete;
    ThrowOnMove& operator=(const ThrowOnMove&) = delete;
    ThrowOnMove(ThrowOnMove&& other) : moves_before_throw(other.moves_before_throw) {
        if (moves_before_throw <= 0) {
            throw CustomError("move failed", 77);
        }
        --moves_before_throw;
    }
    ThrowOnMove& operator=(ThrowOnMove&&) = delete;
};

struct ManualTask {
    struct promise_type {
        std::exception_ptr ex{};
        ManualTask get_return_object() noexcept {
            return ManualTask{
                std::coroutine_handle<promise_type>::from_promise(*this)};
        }
        std::suspend_never initial_suspend() const noexcept { return {}; }
        std::suspend_always final_suspend() const noexcept { return {}; }
        void return_void() const noexcept {}
        void unhandled_exception() noexcept { ex = std::current_exception(); }
    };

    std::coroutine_handle<promise_type> handle{};

    explicit ManualTask(std::coroutine_handle<promise_type> h) noexcept
        : handle(h) {}
    ManualTask(const ManualTask&) = delete;
    ManualTask& operator=(const ManualTask&) = delete;
    ~ManualTask() {
        if (handle) {
            handle.destroy();
        }
    }

    bool done() const noexcept { return handle && handle.done(); }
    std::exception_ptr exception() const noexcept { return handle.promise().ex; }
};

bool TestSyncInPlaceInt() {
    auto coro = []() -> Task<int> {
        int a = co_await FromCallback<int>([](Callback<int> cb) { cb(42); });
        int b = co_await FromCallback<int>(
            [](Callback<int> cb) { cb.SetValue(58); });
        co_return a + b;
    };
    EXPECT_EQ(SyncWait(coro()), 100);
    return true;
}

bool TestSyncInPlaceVoid() {
    int count = 0;
    auto coro = [&count]() -> Task<void> {
        co_await FromCallback([](Callback<> cb) { cb(); });
        ++count;
        co_await FromCallback<void>([](Callback<void> cb) { cb.SetValue(); });
        ++count;
    };
    SyncWait(coro());
    EXPECT_EQ(count, 2);
    return true;
}

bool TestSyncInPlaceMoveOnlyAndNonDefault() {
    NonCopyable::copy_count.store(0);
    auto coro = []() -> Task<int> {
        auto ptr = co_await FromCallback<std::unique_ptr<int>>(
            [](Callback<std::unique_ptr<int>> cb) {
                cb(std::make_unique<int>(17));
            });
        auto nc = co_await FromCallback<NonCopyable>(
            [](Callback<NonCopyable> cb) { cb.SetValue(NonCopyable{25}); });
        auto nd = co_await FromCallback<NonDefaultConstructible>(
            [](Callback<NonDefaultConstructible> cb) {
                cb(NonDefaultConstructible{33});
            });
        co_return *ptr + nc.value + nd.value;
    };
    EXPECT_EQ(SyncWait(coro()), 75);
    EXPECT_EQ(NonCopyable::copy_count.load(), 0);
    return true;
}

bool TestSyncInPlaceExceptionPtrValue() {
    auto coro_val = []() -> Task<std::exception_ptr> {
        co_return co_await FromCallback<std::exception_ptr>(
            [](Callback<std::exception_ptr> cb) {
                cb(std::make_exception_ptr(CustomError("payload", 12)));
            });
    };

    std::exception_ptr returned = SyncWait(coro_val());
    EXPECT_TRUE(returned != nullptr);
    bool caught_payload = false;
    try {
        std::rethrow_exception(returned);
    } catch (const CustomError& e) {
        caught_payload = (e.code == 12 && std::string(e.what()) == "payload");
    }
    EXPECT_TRUE(caught_payload);

    auto coro_throw = []() -> Task<std::exception_ptr> {
        co_return co_await FromCallback<std::exception_ptr>(
            [](Callback<std::exception_ptr> cb) {
                cb.SetException(
                    std::make_exception_ptr(CustomError("thrown", 34)));
            });
    };
    bool caught_thrown = false;
    try {
        (void)SyncWait(coro_throw());
    } catch (const CustomError& e) {
        caught_thrown = (e.code == 34 && std::string(e.what()) == "thrown");
    }
    EXPECT_TRUE(caught_thrown);
    return true;
}

bool TestSyncInPlaceMonostate() {
    auto coro_ok = []() -> Task<std::monostate> {
        co_return co_await FromCallback<std::monostate>(
            [](Callback<std::monostate> cb) { cb(std::monostate{}); });
    };
    (void)SyncWait(coro_ok());

    auto coro_err = []() -> Task<std::monostate> {
        co_return co_await FromCallback<std::monostate>(
            [](Callback<std::monostate> cb) {
                cb.SetException(
                    std::make_exception_ptr(CustomError("mono err", 56)));
            });
    };
    bool caught = false;
    try {
        (void)SyncWait(coro_err());
    } catch (const CustomError& e) {
        caught = (e.code == 56);
    }
    EXPECT_TRUE(caught);
    return true;
}

bool TestSyncInPlaceThrowingMove() {
    auto coro = []() -> Task<int> {
        auto val = co_await FromCallback<ThrowOnMove>(
            [](Callback<ThrowOnMove> cb) {
                cb.SetValue(ThrowOnMove{0});
            });
        co_return val.moves_before_throw;
    };
    bool caught = false;
    try {
        (void)SyncWait(coro());
    } catch (const CustomError& e) {
        caught = (e.code == 77 && std::string(e.what()) == "move failed");
    }
    EXPECT_TRUE(caught);
    return true;
}

bool TestCrossThreadValueAndException() {
    std::thread worker;
    std::atomic<std::thread::id> cb_thread{};

    auto coro_int = [&worker, &cb_thread]() -> Task<int> {
        co_return co_await FromCallback<int>(
            [&worker, &cb_thread](Callback<int> cb) {
                worker = std::thread([cb, &cb_thread] {
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                    cb_thread.store(std::this_thread::get_id());
                    cb(123);
                });
            });
    };
    int val = SyncWait(coro_int());
    worker.join();
    EXPECT_EQ(val, 123);
    EXPECT_TRUE(cb_thread.load() != std::this_thread::get_id());

    auto coro_void = [&worker]() -> Task<void> {
        co_await FromCallback<void>([&worker](Callback<void> cb) {
            worker = std::thread([cb] {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                cb();
            });
        });
    };
    SyncWait(coro_void());
    worker.join();

    auto coro_ptr = [&worker]() -> Task<std::unique_ptr<int>> {
        co_return co_await FromCallback<std::unique_ptr<int>>(
            [&worker](Callback<std::unique_ptr<int>> cb) {
                worker = std::thread([cb] {
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                    cb(std::make_unique<int>(999));
                });
            });
    };
    auto ptr = SyncWait(coro_ptr());
    worker.join();
    EXPECT_TRUE(ptr != nullptr);
    EXPECT_EQ(*ptr, 999);

    auto coro_ex = [&worker]() -> Task<int> {
        co_return co_await FromCallback<int>([&worker](Callback<int> cb) {
            worker = std::thread([cb] {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                cb.SetException(
                    std::make_exception_ptr(CustomError("async fail", 88)));
            });
        });
    };
    bool caught = false;
    try {
        (void)SyncWait(coro_ex());
    } catch (const CustomError& e) {
        caught = (e.code == 88 && std::string(e.what()) == "async fail");
    }
    worker.join();
    EXPECT_TRUE(caught);
    return true;
}

bool TestCrossThreadRaceStress() {
    constexpr int kIterations = 1000;
    for (int i = 0; i < kIterations; ++i) {
        std::thread worker;
        auto coro = [&worker, i]() -> Task<int> {
            co_return co_await FromCallback<int>([&worker, i](Callback<int> cb) {
                worker = std::thread([cb, i] { cb(i); });
            });
        };
        int res = SyncWait(coro());
        worker.join();
        EXPECT_EQ(res, i);
    }

    std::atomic<int> void_done{0};
    for (int i = 0; i < kIterations; ++i) {
        std::thread worker;
        auto coro = [&worker, &void_done]() -> Task<void> {
            co_await FromCallback<void>([&worker](Callback<void> cb) {
                worker = std::thread([cb] { cb(); });
            });
            void_done.fetch_add(1, std::memory_order_relaxed);
        };
        SyncWait(coro());
        worker.join();
    }
    EXPECT_EQ(void_done.load(), kIterations);
    return true;
}

bool TestConcurrentDuplicateCallbacks() {
    constexpr int kIterations = 200;
    constexpr int kThreads = 8;

    for (int iter = 0; iter < kIterations; ++iter) {
        std::atomic<int> resume_count{0};
        std::atomic<int> ready{0};
        std::vector<std::thread> threads;
        threads.reserve(kThreads);

        auto coro = [&threads, &resume_count, &ready]() -> Task<int> {
            int value = co_await FromCallback<int>(
                [&threads, &ready](Callback<int> cb) {
                    for (int t = 0; t < kThreads; ++t) {
                        threads.emplace_back([cb, t, &ready] {
                            ready.fetch_add(1, std::memory_order_release);
                            while (ready.load(std::memory_order_acquire) <
                                   kThreads) {
                                std::this_thread::yield();
                            }
                            if (t == 0) {
                                cb.SetException(std::make_exception_ptr(
                                    CustomError("race err", -1)));
                            } else {
                                cb.SetValue(100 + t);
                            }
                        });
                    }
                });
            resume_count.fetch_add(1, std::memory_order_relaxed);
            co_return value;
        };

        bool caught = false;
        int result = 0;
        try {
            result = SyncWait(coro());
        } catch (const CustomError& e) {
            caught = (e.code == -1);
            resume_count.fetch_add(1, std::memory_order_relaxed);
        }

        for (auto& th : threads) {
            th.join();
        }

        EXPECT_EQ(resume_count.load(), 1);
        if (!caught) {
            EXPECT_TRUE(result >= 101 && result < 100 + kThreads);
        }
    }

    for (int iter = 0; iter < kIterations; ++iter) {
        std::atomic<int> resume_count{0};
        std::atomic<int> ready{0};
        std::vector<std::thread> threads;
        threads.reserve(kThreads);

        auto coro = [&threads, &resume_count, &ready]() -> Task<void> {
            co_await FromCallback<void>([&threads, &ready](Callback<void> cb) {
                for (int t = 0; t < kThreads; ++t) {
                    threads.emplace_back([cb, t, &ready] {
                        ready.fetch_add(1, std::memory_order_release);
                        while (ready.load(std::memory_order_acquire) <
                               kThreads) {
                            std::this_thread::yield();
                        }
                        if (t % 2 == 0) {
                            cb();
                        } else {
                            cb.SetException(std::make_exception_ptr(
                                CustomError("void race", -2)));
                        }
                    });
                }
            });
            resume_count.fetch_add(1, std::memory_order_relaxed);
        };

        int err_code = 0;
        try {
            SyncWait(coro());
        } catch (const CustomError& e) {
            err_code = e.code;
            resume_count.fetch_add(1, std::memory_order_relaxed);
        }

        for (auto& th : threads) {
            th.join();
        }
        if (err_code != 0) {
            EXPECT_EQ(err_code, -2);
        }
        EXPECT_EQ(resume_count.load(), 1);
    }

    return true;
}

bool TestStartFnThrowsBeforeCallback() {
    std::thread late_worker;
    auto coro = [&late_worker]() -> Task<int> {
        co_return co_await FromCallback<int>([&late_worker](Callback<int> cb) {
            late_worker = std::thread([cb] {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                cb(999);
            });
            throw CustomError("start failed", 404);
        });
    };

    bool caught = false;
    try {
        (void)SyncWait(coro());
    } catch (const CustomError& e) {
        caught = (e.code == 404 && std::string(e.what()) == "start failed");
    }
    late_worker.join();
    EXPECT_TRUE(caught);
    return true;
}

bool TestStartFnThrowsAfterCallback() {
    // Case 1: synchronous callback fires, then start_fn throws.
    std::atomic<int> resume_count{0};
    auto coro_sync = [&resume_count]() -> Task<int> {
        int val = co_await FromCallback<int>([](Callback<int> cb) {
            cb(321);
            throw CustomError("ignored after sync cb", 500);
        });
        resume_count.fetch_add(1, std::memory_order_relaxed);
        co_return val;
    };
    EXPECT_EQ(SyncWait(coro_sync()), 321);
    EXPECT_EQ(resume_count.load(), 1);

    // Case 2: void callback fires, then start_fn throws.
    std::atomic<int> void_resume_count{0};
    auto coro_void = [&void_resume_count]() -> Task<void> {
        co_await FromCallback<void>([](Callback<void> cb) {
            cb();
            throw CustomError("ignored after void cb", 501);
        });
        void_resume_count.fetch_add(1, std::memory_order_relaxed);
    };
    SyncWait(coro_void());
    EXPECT_EQ(void_resume_count.load(), 1);

    // Case 3: racing background callback + start_fn throw (must never double
    // resume; winner must be either cb value or start_fn exception).
    for (int i = 0; i < 200; ++i) {
        std::thread worker;
        std::atomic<int> count{0};
        auto coro_race = [&worker, &count, i]() -> Task<int> {
            int val = co_await FromCallback<int>([&worker, i](Callback<int> cb) {
                worker = std::thread([cb, i] { cb(i); });
                throw CustomError("start race err", -9);
            });
            count.fetch_add(1, std::memory_order_relaxed);
            co_return val;
        };

        bool got_value = false;
        int got = -1;
        int err_code = 0;
        try {
            got = SyncWait(coro_race());
            got_value = true;
        } catch (const CustomError& e) {
            err_code = e.code;
            count.fetch_add(1, std::memory_order_relaxed);
        }
        worker.join();
        if (got_value) {
            EXPECT_EQ(got, i);
        } else {
            EXPECT_EQ(err_code, -9);
        }
        EXPECT_EQ(count.load(), 1);
    }

    return true;
}

bool TestDeferredCallbackAfterStartFnReturns() {
    auto holder = std::make_unique<Callback<int>>();
    int observed = -1;

    auto start = [&holder, &observed]() -> ManualTask {
        observed = co_await FromCallback<int>([&holder](Callback<int> cb) {
            *holder = std::move(cb);
        });
        // Destroy the Callback holder itself inside the resumed coroutine to
        // ensure CompleteCallbackState never touches Callback/state afterwards.
        holder.reset();
    };

    ManualTask task = start();
    EXPECT_TRUE(!task.done());
    EXPECT_EQ(observed, -1);

    (*holder)(777);

    EXPECT_TRUE(task.done());
    EXPECT_TRUE(task.exception() == nullptr);
    EXPECT_EQ(observed, 777);
    EXPECT_TRUE(holder == nullptr);
    return true;
}

bool TestMoveOnlyStartFn() {
    auto payload = std::make_unique<int>(55);
    auto coro = [p = std::move(payload)]() mutable -> Task<int> {
        co_return co_await FromCallback<int>(
            [q = std::move(p)](Callback<int> cb) mutable {
                cb(*q);
                q.reset();
            });
    };
    EXPECT_EQ(SyncWait(coro()), 55);
    return true;
}

bool TestMovedFromCallbackIsNoOp() {
    Callback<int> empty_int;
    empty_int.SetValue(1);
    empty_int(2);
    empty_int.SetException(std::make_exception_ptr(std::runtime_error("x")));

    Callback<void> empty_void;
    empty_void.SetValue();
    empty_void();
    empty_void.SetException(std::make_exception_ptr(std::runtime_error("y")));

    auto coro = []() -> Task<int> {
        co_return co_await FromCallback<int>([](Callback<int> cb) {
            Callback<int> moved = std::move(cb);
            // Calling the moved-from source must be ignored.
            cb.SetValue(1);
            moved.SetValue(42);
        });
    };
    EXPECT_EQ(SyncWait(coro()), 42);
    return true;
}

bool TestCoroTryCatch() {
    std::thread worker;
    auto coro = [&worker]() -> Task<int> {
        int caught_sum = 0;
        try {
            (void)co_await FromCallback<int>([](Callback<int> cb) {
                cb.SetException(std::make_exception_ptr(CustomError("a", 1)));
            });
            co_return -1;
        } catch (const CustomError& e) {
            caught_sum += e.code;
        }

        try {
            (void)co_await FromCallback<int>([](Callback<int>) {
                throw CustomError("b", 2);
            });
            co_return -2;
        } catch (const CustomError& e) {
            caught_sum += e.code;
        }

        try {
            (void)co_await FromCallback<int>([&worker](Callback<int> cb) {
                worker = std::thread([cb] {
                    cb.SetException(
                        std::make_exception_ptr(CustomError("c", 4)));
                });
            });
            co_return -3;
        } catch (const CustomError& e) {
            caught_sum += e.code;
        }

        co_return caught_sum;
    };

    int result = SyncWait(coro());
    if (worker.joinable()) {
        worker.join();
    }
    EXPECT_EQ(result, 7);
    return true;
}

}  // namespace

int main() {
    struct TestCase {
        const char* name;
        bool (*fn)();
    };

    const TestCase cases[] = {
        {"SyncInPlaceInt", TestSyncInPlaceInt},
        {"SyncInPlaceVoid", TestSyncInPlaceVoid},
        {"SyncInPlaceMoveOnlyAndNonDefault", TestSyncInPlaceMoveOnlyAndNonDefault},
        {"SyncInPlaceExceptionPtrValue", TestSyncInPlaceExceptionPtrValue},
        {"SyncInPlaceMonostate", TestSyncInPlaceMonostate},
        {"SyncInPlaceThrowingMove", TestSyncInPlaceThrowingMove},
        {"CrossThreadValueAndException", TestCrossThreadValueAndException},
        {"CrossThreadRaceStress", TestCrossThreadRaceStress},
        {"ConcurrentDuplicateCallbacks", TestConcurrentDuplicateCallbacks},
        {"StartFnThrowsBeforeCallback", TestStartFnThrowsBeforeCallback},
        {"StartFnThrowsAfterCallback", TestStartFnThrowsAfterCallback},
        {"DeferredCallbackAfterStartFnReturns",
         TestDeferredCallbackAfterStartFnReturns},
        {"MoveOnlyStartFn", TestMoveOnlyStartFn},
        {"MovedFromCallbackIsNoOp", TestMovedFromCallbackIsNoOp},
        {"CoroTryCatch", TestCoroTryCatch},
    };

    int failed = 0;
    for (const auto& tc : cases) {
        if (tc.fn()) {
            std::printf("[PASS] %s\n", tc.name);
        } else {
            std::printf("[FAIL] %s\n", tc.name);
            ++failed;
        }
    }
    return failed == 0 ? 0 : 1;
}
