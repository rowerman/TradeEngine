#include "te/coro/task.h"

#include <coroutine>
#include <cstdio>
#include <exception>
#include <memory>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>

namespace {

using te::coro::Task;

// Compile-time contract checks.
template <typename T>
concept HasCoAwait = requires(T&& value) {
    std::forward<T>(value).operator co_await();
};

static_assert(!std::is_copy_constructible_v<Task<int>>);
static_assert(!std::is_copy_assignable_v<Task<int>>);
static_assert(std::is_nothrow_move_constructible_v<Task<int>>);
static_assert(std::is_nothrow_move_assignable_v<Task<int>>);

static_assert(!std::is_copy_constructible_v<Task<void>>);
static_assert(!std::is_copy_assignable_v<Task<void>>);
static_assert(std::is_nothrow_move_constructible_v<Task<void>>);
static_assert(std::is_nothrow_move_assignable_v<Task<void>>);

static_assert(!HasCoAwait<Task<int>&>);
static_assert(!HasCoAwait<const Task<int>&>);
static_assert(HasCoAwait<Task<int>&&>);
static_assert(HasCoAwait<Task<int>>);

static_assert(!HasCoAwait<Task<void>&>);
static_assert(!HasCoAwait<const Task<void>&>);
static_assert(HasCoAwait<Task<void>&&>);
static_assert(HasCoAwait<Task<void>>);

using FinalAwaiter = te::coro::detail::TaskPromiseBase::FinalAwaiter;
static_assert(noexcept(std::declval<const FinalAwaiter&>().await_ready()));
static_assert(
    noexcept(std::declval<const FinalAwaiter&>().await_suspend(
        std::declval<std::coroutine_handle<Task<int>::promise_type>>())));
static_assert(noexcept(std::declval<const FinalAwaiter&>().await_resume()));
static_assert(
    noexcept(std::declval<Task<int>::promise_type&>().final_suspend()));
static_assert(
    noexcept(std::declval<Task<int>::promise_type&>().unhandled_exception()));
static_assert(
    noexcept(std::declval<Task<void>::promise_type&>().final_suspend()));
static_assert(
    noexcept(std::declval<Task<void>::promise_type&>().unhandled_exception()));

// Minimal single-thread test driver (intentionally local to unit tests;
// SyncWait belongs to F2.1).
template <typename T>
struct TestRunner {
    struct promise_type {
        std::variant<std::monostate, T, std::exception_ptr> result{};

        TestRunner get_return_object() noexcept {
            return TestRunner{
                std::coroutine_handle<promise_type>::from_promise(*this)};
        }
        std::suspend_always initial_suspend() noexcept { return {}; }
        std::suspend_always final_suspend() noexcept { return {}; }
        void return_value(T value) noexcept(
            std::is_nothrow_move_constructible_v<T>) {
            result.template emplace<1>(std::move(value));
        }
        void unhandled_exception() noexcept {
            result.template emplace<2>(std::current_exception());
        }
    };

    explicit TestRunner(std::coroutine_handle<promise_type> h) noexcept
        : handle(h) {}
    TestRunner(const TestRunner&) = delete;
    TestRunner& operator=(const TestRunner&) = delete;
    ~TestRunner() {
        if (handle) {
            handle.destroy();
        }
    }

    std::coroutine_handle<promise_type> handle;
};

template <>
struct TestRunner<void> {
    struct promise_type {
        std::exception_ptr exception{};

        TestRunner get_return_object() noexcept {
            return TestRunner{
                std::coroutine_handle<promise_type>::from_promise(*this)};
        }
        std::suspend_always initial_suspend() noexcept { return {}; }
        std::suspend_always final_suspend() noexcept { return {}; }
        void return_void() noexcept {}
        void unhandled_exception() noexcept {
            exception = std::current_exception();
        }
    };

    explicit TestRunner(std::coroutine_handle<promise_type> h) noexcept
        : handle(h) {}
    TestRunner(const TestRunner&) = delete;
    TestRunner& operator=(const TestRunner&) = delete;
    ~TestRunner() {
        if (handle) {
            handle.destroy();
        }
    }

    std::coroutine_handle<promise_type> handle;
};

template <typename T>
TestRunner<T> DriveTask(Task<T> task) {
    co_return co_await std::move(task);
}

TestRunner<void> DriveVoidTask(Task<void> task) {
    co_await std::move(task);
}

template <typename T>
T RunTask(Task<T>&& task) {
    auto runner = DriveTask(std::move(task));
    while (!runner.handle.done()) {
        runner.handle.resume();
    }
    if (runner.handle.promise().result.index() == 2) {
        std::rethrow_exception(
            std::move(std::get<2>(runner.handle.promise().result)));
    }
    return std::move(std::get<1>(runner.handle.promise().result));
}

void RunTask(Task<void>&& task) {
    auto runner = DriveVoidTask(std::move(task));
    while (!runner.handle.done()) {
        runner.handle.resume();
    }
    if (runner.handle.promise().exception) {
        std::rethrow_exception(runner.handle.promise().exception);
    }
}

template <typename T>
void SelfMoveAssign(T& a, T& b) {
    a = std::move(b);
}

bool Check(bool condition, const char* message) {
    if (!condition) {
        std::fprintf(stderr, "task_test failed: %s\n", message);
        return false;
    }
    return true;
}

struct AggregatePair {
    int a;
    int b;
};

struct NonDefaultPair {
    int a;
    int b;
    NonDefaultPair(int x, int y) : a(x), b(y) {}
};

Task<int> ReturnInt(int x) { co_return x * 2; }

Task<std::string> ReturnString(std::string s) {
    co_return s + "_ok";
}

Task<void> ReturnVoid(int* out) {
    *out = 99;
    co_return;
}

Task<std::unique_ptr<int>> ReturnMoveOnly(int v) {
    co_return std::make_unique<int>(v);
}

Task<AggregatePair> ReturnAggregateBraced() { co_return {1, 2}; }

Task<NonDefaultPair> ReturnNonDefaultBraced() { co_return {3, 4}; }

Task<std::exception_ptr> ReturnExceptionPtrValue() {
    co_return std::make_exception_ptr(std::runtime_error("payload"));
}

Task<std::exception_ptr> ThrowFromExceptionPtrTask() {
    throw std::logic_error("thrown_from_eptr_task");
    co_return std::exception_ptr{};
}

Task<std::monostate> ReturnMonostateValue(bool use_braces) {
    if (use_braces) {
        co_return {};
    }
    co_return std::monostate{};
}

Task<std::monostate> ThrowFromMonostateTask() {
    throw std::runtime_error("thrown_from_monostate_task");
    co_return std::monostate{};
}

Task<int> ThrowIntTask() {
    throw std::runtime_error("int_boom");
    co_return 0;
}

Task<void> ThrowVoidTask() {
    throw std::invalid_argument("void_boom");
    co_return;
}

Task<int> NestedLeaf(int x) { co_return x + 1; }

Task<int> NestedMiddle(int x) {
    int v = co_await NestedLeaf(x);
    co_return v * 10;
}

Task<int> NestedOuter(int x) {
    int v = co_await NestedMiddle(x);
    co_return v + 5;
}

Task<void> NestedThrowOuter() {
    co_await ThrowVoidTask();
    co_return;
}

Task<int> LazyFlagTask(bool* started, int value) {
    *started = true;
    co_return value;
}

Task<void> LazyVoidFlagTask(bool* started) {
    *started = true;
    co_return;
}

Task<std::string> UnstartedWithAllocation(std::string payload,
                                          std::unique_ptr<int> ptr) {
    co_return payload + std::to_string(*ptr);
}

bool TestBasicAndNested() {
    if (!Check(RunTask(ReturnInt(21)) == 42, "ReturnInt mismatch")) {
        return false;
    }
    if (!Check(RunTask(ReturnString("coro")) == "coro_ok",
               "ReturnString mismatch")) {
        return false;
    }

    int out = 0;
    RunTask(ReturnVoid(&out));
    if (!Check(out == 99, "ReturnVoid side effect mismatch")) {
        return false;
    }

    if (!Check(RunTask(NestedOuter(3)) == 45, "NestedOuter mismatch")) {
        return false;
    }
    return true;
}

bool TestMoveOnlyAndBraced() {
    auto ptr = RunTask(ReturnMoveOnly(77));
    if (!Check(ptr != nullptr && *ptr == 77, "ReturnMoveOnly mismatch")) {
        return false;
    }

    auto agg = RunTask(ReturnAggregateBraced());
    if (!Check(agg.a == 1 && agg.b == 2, "ReturnAggregateBraced mismatch")) {
        return false;
    }

    auto nd = RunTask(ReturnNonDefaultBraced());
    if (!Check(nd.a == 3 && nd.b == 4, "ReturnNonDefaultBraced mismatch")) {
        return false;
    }
    return true;
}

bool TestVariantCollisionTypes() {
    std::exception_ptr payload = RunTask(ReturnExceptionPtrValue());
    if (!Check(static_cast<bool>(payload),
               "ReturnExceptionPtrValue returned null exception_ptr")) {
        return false;
    }
    bool caught_payload = false;
    try {
        std::rethrow_exception(payload);
    } catch (const std::runtime_error& e) {
        caught_payload = (std::string(e.what()) == "payload");
    }
    if (!Check(caught_payload, "exception_ptr payload content mismatch")) {
        return false;
    }

    bool caught_eptr_throw = false;
    try {
        (void)RunTask(ThrowFromExceptionPtrTask());
    } catch (const std::logic_error& e) {
        caught_eptr_throw = (std::string(e.what()) == "thrown_from_eptr_task");
    }
    if (!Check(caught_eptr_throw,
               "ThrowFromExceptionPtrTask did not rethrow")) {
        return false;
    }

    (void)RunTask(ReturnMonostateValue(false));
    (void)RunTask(ReturnMonostateValue(true));

    bool caught_mono_throw = false;
    try {
        (void)RunTask(ThrowFromMonostateTask());
    } catch (const std::runtime_error& e) {
        caught_mono_throw =
            (std::string(e.what()) == "thrown_from_monostate_task");
    }
    if (!Check(caught_mono_throw, "ThrowFromMonostateTask did not rethrow")) {
        return false;
    }
    return true;
}

bool TestExceptions() {
    bool caught_int = false;
    try {
        (void)RunTask(ThrowIntTask());
    } catch (const std::runtime_error& e) {
        caught_int = (std::string(e.what()) == "int_boom");
    }
    if (!Check(caught_int, "ThrowIntTask did not rethrow expected error")) {
        return false;
    }

    bool caught_void = false;
    try {
        RunTask(NestedThrowOuter());
    } catch (const std::invalid_argument& e) {
        caught_void = (std::string(e.what()) == "void_boom");
    }
    if (!Check(caught_void,
               "NestedThrowOuter did not rethrow expected error")) {
        return false;
    }
    return true;
}

bool TestMovedFromAndSelfMove() {
    Task<int> empty_default;
    if (!Check(!empty_default.valid() && empty_default.done(),
               "default Task<int> should be empty")) {
        return false;
    }
    bool caught_default = false;
    try {
        (void)RunTask(std::move(empty_default));
    } catch (const std::logic_error&) {
        caught_default = true;
    }
    if (!Check(caught_default,
               "co_await default empty Task<int> should throw logic_error")) {
        return false;
    }

    Task<int> original = ReturnInt(5);
    Task<int> moved = std::move(original);
    if (!Check(!original.valid() && moved.valid(),
               "move ctor state mismatch")) {
        return false;
    }
    bool caught_moved = false;
    try {
        (void)RunTask(std::move(original));
    } catch (const std::logic_error&) {
        caught_moved = true;
    }
    if (!Check(caught_moved,
               "co_await moved-from Task<int> should throw logic_error")) {
        return false;
    }

    SelfMoveAssign(moved, moved);
    if (!Check(moved.valid() && RunTask(std::move(moved)) == 10,
               "self-move assign broke Task<int>")) {
        return false;
    }

    // Move assignment over an existing unstarted task should destroy old frame.
    bool old_started = false;
    Task<int> overwrite = LazyFlagTask(&old_started, 1);
    overwrite = ReturnInt(8);
    if (!Check(!old_started && RunTask(std::move(overwrite)) == 16,
               "move assignment overwrite mismatch")) {
        return false;
    }

    // Void task moved-from and self-move checks.
    bool void_flag = false;
    Task<void> void_original = LazyVoidFlagTask(&void_flag);
    Task<void> void_moved = std::move(void_original);
    bool caught_void_empty = false;
    try {
        RunTask(std::move(void_original));
    } catch (const std::logic_error&) {
        caught_void_empty = true;
    }
    if (!Check(caught_void_empty,
               "co_await moved-from Task<void> should throw logic_error")) {
        return false;
    }

    SelfMoveAssign(void_moved, void_moved);
    RunTask(std::move(void_moved));
    if (!Check(void_flag, "self-move assign broke Task<void>")) {
        return false;
    }

    return true;
}

bool TestLazyStartAndUnstartedDestroy() {
    bool int_started = false;
    Task<int> lazy_int = LazyFlagTask(&int_started, 123);
    if (!Check(!int_started && lazy_int.valid() && !lazy_int.done(),
               "Task<int> should be lazy before co_await")) {
        return false;
    }
    if (!Check(RunTask(std::move(lazy_int)) == 123 && int_started,
               "Task<int> did not execute on co_await")) {
        return false;
    }

    bool void_started = false;
    Task<void> lazy_void = LazyVoidFlagTask(&void_started);
    if (!Check(!void_started && lazy_void.valid() && !lazy_void.done(),
               "Task<void> should be lazy before co_await")) {
        return false;
    }
    RunTask(std::move(lazy_void));
    if (!Check(void_started, "Task<void> did not execute on co_await")) {
        return false;
    }

    // Destroy unstarted tasks carrying heap allocations (checked under ASan).
    bool unused_started = false;
    {
        Task<int> discarded_int = LazyFlagTask(&unused_started, 7);
        Task<void> discarded_void = LazyVoidFlagTask(&unused_started);
        Task<std::string> discarded_alloc = UnstartedWithAllocation(
            std::string(128, 'x'), std::make_unique<int>(9));
        (void)discarded_int;
        (void)discarded_void;
        (void)discarded_alloc;
    }
    if (!Check(!unused_started, "discarded tasks must never execute")) {
        return false;
    }
    return true;
}

}  // namespace

int main() {
    if (!TestBasicAndNested()) {
        return 1;
    }
    if (!TestMoveOnlyAndBraced()) {
        return 1;
    }
    if (!TestVariantCollisionTypes()) {
        return 1;
    }
    if (!TestExceptions()) {
        return 1;
    }
    if (!TestMovedFromAndSelfMove()) {
        return 1;
    }
    if (!TestLazyStartAndUnstartedDestroy()) {
        return 1;
    }
    return 0;
}
