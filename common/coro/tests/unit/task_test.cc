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

static_assert(!std::is_copy_constructible_v<Task<int&>>);
static_assert(!std::is_copy_assignable_v<Task<int&>>);
static_assert(std::is_nothrow_move_constructible_v<Task<int&>>);
static_assert(std::is_nothrow_move_assignable_v<Task<int&>>);

static_assert(!std::is_copy_constructible_v<Task<const int&>>);
static_assert(!std::is_copy_assignable_v<Task<const int&>>);
static_assert(std::is_nothrow_move_constructible_v<Task<const int&>>);
static_assert(std::is_nothrow_move_assignable_v<Task<const int&>>);

static_assert(!HasCoAwait<Task<int>&>);
static_assert(!HasCoAwait<const Task<int>&>);
static_assert(HasCoAwait<Task<int>&&>);
static_assert(HasCoAwait<Task<int>>);

static_assert(!HasCoAwait<Task<void>&>);
static_assert(!HasCoAwait<const Task<void>&>);
static_assert(HasCoAwait<Task<void>&&>);
static_assert(HasCoAwait<Task<void>>);

static_assert(!HasCoAwait<Task<int&>&>);
static_assert(!HasCoAwait<const Task<int&>&>);
static_assert(HasCoAwait<Task<int&>&&>);
static_assert(HasCoAwait<Task<int&>>);

static_assert(!HasCoAwait<Task<const int&>&>);
static_assert(!HasCoAwait<const Task<const int&>&>);
static_assert(HasCoAwait<Task<const int&>&&>);
static_assert(HasCoAwait<Task<const int&>>);

static_assert(std::is_same_v<Task<int>::value_type, int>);
static_assert(std::is_same_v<Task<void>::value_type, void>);
static_assert(std::is_same_v<Task<int&>::value_type, int&>);
static_assert(std::is_same_v<Task<const int&>::value_type, const int&>);
static_assert(
    std::is_same_v<
        decltype(std::declval<Task<int&>>().operator co_await().await_resume()),
        int&>);
static_assert(
    std::is_same_v<decltype(std::declval<Task<const int&>>()
                                .operator co_await()
                                .await_resume()),
                   const int&>);
static_assert(!std::is_constructible_v<Task<int>::Awaiter,
                                       Task<int>::handle_type, bool>);
static_assert(!std::is_constructible_v<Task<int&>::Awaiter,
                                       Task<int&>::handle_type, bool>);

template <typename Promise, typename Arg>
concept CanReturnValue = requires(Promise& p, Arg&& arg) {
    p.return_value(std::forward<Arg>(arg));
};

static_assert(CanReturnValue<Task<int&>::promise_type, int&>);
static_assert(!CanReturnValue<Task<int&>::promise_type, const int&>);
static_assert(!CanReturnValue<Task<int&>::promise_type, int>);
static_assert(CanReturnValue<Task<const int&>::promise_type, int&>);
static_assert(CanReturnValue<Task<const int&>::promise_type, const int&>);
static_assert(!CanReturnValue<Task<const int&>::promise_type, int>);
static_assert(!CanReturnValue<Task<const int&>::promise_type, const int&&>);

using FinalAwaiter = te::coro::detail::TaskPromiseBase::FinalAwaiter;
static_assert(noexcept(std::declval<const FinalAwaiter&>().await_ready()));
static_assert(
    noexcept(std::declval<const FinalAwaiter&>().await_suspend(
        std::declval<std::coroutine_handle<Task<int>::promise_type>>())));
static_assert(
    noexcept(std::declval<const FinalAwaiter&>().await_suspend(
        std::declval<std::coroutine_handle<Task<int&>::promise_type>>())));
static_assert(noexcept(std::declval<const FinalAwaiter&>().await_resume()));
static_assert(
    noexcept(std::declval<Task<int>::promise_type&>().final_suspend()));
static_assert(
    noexcept(std::declval<Task<int>::promise_type&>().unhandled_exception()));
static_assert(
    noexcept(std::declval<Task<void>::promise_type&>().final_suspend()));
static_assert(
    noexcept(std::declval<Task<void>::promise_type&>().unhandled_exception()));
static_assert(
    noexcept(std::declval<Task<int&>::promise_type&>().final_suspend()));
static_assert(
    noexcept(std::declval<Task<int&>::promise_type&>().unhandled_exception()));
static_assert(noexcept(std::declval<Task<int&>::promise_type&>().return_value(
    std::declval<int&>())));
static_assert(
    noexcept(std::declval<Task<const int&>::promise_type&>().return_value(
        std::declval<const int&>())));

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
struct TestRunner<T&> {
    struct promise_type {
        T* value = nullptr;
        std::exception_ptr exception{};

        TestRunner get_return_object() noexcept {
            return TestRunner{
                std::coroutine_handle<promise_type>::from_promise(*this)};
        }
        std::suspend_always initial_suspend() noexcept { return {}; }
        std::suspend_always final_suspend() noexcept { return {}; }
        void return_value(T& ref) noexcept { value = std::addressof(ref); }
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

template <typename T>
T& RunTask(Task<T&>&& task) {
    auto runner = DriveTask(std::move(task));
    while (!runner.handle.done()) {
        runner.handle.resume();
    }
    if (runner.handle.promise().exception) {
        std::rethrow_exception(runner.handle.promise().exception);
    }
    return *runner.handle.promise().value;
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

Task<std::exception_ptr> ReturnEmptyExceptionPtrValue() {
    co_return std::exception_ptr{};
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

    std::exception_ptr empty_payload = RunTask(ReturnEmptyExceptionPtrValue());
    if (!Check(!static_cast<bool>(empty_payload),
               "ReturnEmptyExceptionPtrValue should remain null")) {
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

struct MutableStruct {
    int id = 0;
    std::string tag;
};

struct CopyCounted {
    int value = 0;
    static inline int copies = 0;
    static inline int moves = 0;

    explicit CopyCounted(int v) : value(v) {}
    CopyCounted(const CopyCounted& other) : value(other.value) { ++copies; }
    CopyCounted(CopyCounted&& other) noexcept : value(other.value) { ++moves; }
    CopyCounted& operator=(const CopyCounted& other) {
        value = other.value;
        ++copies;
        return *this;
    }
    CopyCounted& operator=(CopyCounted&& other) noexcept {
        value = other.value;
        ++moves;
        return *this;
    }
};

struct Immovable {
    int value = 0;
    explicit Immovable(int v) : value(v) {}
    Immovable(const Immovable&) = delete;
    Immovable& operator=(const Immovable&) = delete;
    Immovable(Immovable&&) = delete;
    Immovable& operator=(Immovable&&) = delete;
};

struct WeirdAddressOf {
    int value = 0;
    explicit WeirdAddressOf(int v) : value(v) {}
    WeirdAddressOf* operator&() noexcept { return nullptr; }
    const WeirdAddressOf* operator&() const noexcept { return nullptr; }
};

Task<int&> ReturnIntRef(int& x) { co_return x; }

Task<MutableStruct&> ReturnStructRef(MutableStruct& s) { co_return s; }

Task<CopyCounted&> ReturnCountedRef(CopyCounted& c) { co_return c; }

Task<const CopyCounted&> ReturnConstCountedRef(const CopyCounted& c) {
    co_return c;
}

Task<Immovable&> ReturnImmovableRef(Immovable& im) { co_return im; }

Task<const Immovable&> ReturnConstImmovableRef(const Immovable& im) {
    co_return im;
}

Task<WeirdAddressOf&> ReturnWeirdAddressRef(WeirdAddressOf& w) { co_return w; }

Task<const WeirdAddressOf&> ReturnConstWeirdAddressRef(
    const WeirdAddressOf& w) {
    co_return w;
}

Task<int&> NestedRefLeaf(int& x) { co_return x; }

Task<int&> NestedRefOuter(int& x) {
    int& r = co_await NestedRefLeaf(x);
    r += 10;
    co_return r;
}

Task<int&> ThrowIntRefTask(int& fallback) {
    throw std::runtime_error("ref_boom");
    co_return fallback;
}

Task<int&> LazyRefFlagTask(bool* started, int& target) {
    *started = true;
    co_return target;
}

bool TestReferenceSpecialization() {
    // Mutable lvalue references (int& and custom struct&).
    int x = 10;
    int& rx = RunTask(ReturnIntRef(x));
    if (!Check(std::addressof(rx) == std::addressof(x) && rx == 10,
               "ReturnIntRef identity mismatch")) {
        return false;
    }
    rx = 42;
    if (!Check(x == 42, "mutation through Task<int&> must be visible")) {
        return false;
    }

    MutableStruct ms{1, "before"};
    MutableStruct& rms = RunTask(ReturnStructRef(ms));
    rms.id = 99;
    rms.tag = "after";
    if (!Check(std::addressof(rms) == std::addressof(ms) && ms.id == 99 &&
                   ms.tag == "after",
               "mutation through Task<MutableStruct&> must be visible")) {
        return false;
    }

    // Zero-copy checks (counter + non-copyable/non-movable).
    CopyCounted::copies = 0;
    CopyCounted::moves = 0;
    CopyCounted cc{55};
    CopyCounted& rcc = RunTask(ReturnCountedRef(cc));
    Task<const CopyCounted&> const_cc_task = ReturnConstCountedRef(cc);
    const CopyCounted& crcc = RunTask(std::move(const_cc_task));
    if (!Check(std::addressof(rcc) == std::addressof(cc) &&
                   std::addressof(crcc) == std::addressof(cc) &&
                   CopyCounted::copies == 0 && CopyCounted::moves == 0,
               "Task<T&> and Task<const T&> must not copy or move")) {
        return false;
    }

    Immovable imm{123};
    Immovable& rimm = RunTask(ReturnImmovableRef(imm));
    rimm.value = 456;
    Task<const Immovable&> const_imm_task = ReturnConstImmovableRef(imm);
    const Immovable& crimm = RunTask(std::move(const_imm_task));
    if (!Check(std::addressof(rimm) == std::addressof(imm) &&
                   std::addressof(crimm) == std::addressof(imm) &&
                   imm.value == 456 && crimm.value == 456,
               "Task<Immovable&> / Task<const Immovable&> mismatch")) {
        return false;
    }

    // Overloaded operator& safety (must use std::addressof).
    WeirdAddressOf weird{7};
    WeirdAddressOf& rweird = RunTask(ReturnWeirdAddressRef(weird));
    Task<const WeirdAddressOf&> const_weird_task =
        ReturnConstWeirdAddressRef(weird);
    const WeirdAddressOf& crweird = RunTask(std::move(const_weird_task));
    rweird.value = 88;
    if (!Check(std::addressof(rweird) == std::addressof(weird) &&
                   std::addressof(crweird) == std::addressof(weird) &&
                   weird.value == 88 && crweird.value == 88,
               "Task<T&> must survive overloaded operator&")) {
        return false;
    }

    // Nested co_await Task<T&> and exception rethrow.
    int nested_target = 5;
    int& nested_ref = RunTask(NestedRefOuter(nested_target));
    nested_ref *= 2;
    if (!Check(std::addressof(nested_ref) == std::addressof(nested_target) &&
                   nested_target == 30,
               "NestedRefOuter identity/mutation mismatch")) {
        return false;
    }

    bool caught_ref_throw = false;
    try {
        (void)RunTask(ThrowIntRefTask(nested_target));
    } catch (const std::runtime_error& e) {
        caught_ref_throw = (std::string(e.what()) == "ref_boom");
    }
    if (!Check(caught_ref_throw,
               "ThrowIntRefTask did not rethrow expected error")) {
        return false;
    }

    // Move-only, self-move assign, empty/moved-from throw, lazy start,
    // and unstarted destruction.
    Task<int&> empty_ref;
    if (!Check(!empty_ref.valid() && empty_ref.done(),
               "default Task<int&> should be empty")) {
        return false;
    }
    bool caught_default_ref = false;
    try {
        (void)RunTask(std::move(empty_ref));
    } catch (const std::logic_error&) {
        caught_default_ref = true;
    }
    if (!Check(caught_default_ref,
               "co_await empty Task<int&> should throw logic_error")) {
        return false;
    }

    bool started = false;
    int lazy_target = 77;
    Task<int&> lazy_ref = LazyRefFlagTask(&started, lazy_target);
    if (!Check(!started && lazy_ref.valid() && !lazy_ref.done(),
               "Task<int&> should be lazy before co_await")) {
        return false;
    }
    Task<int&> moved_ref = std::move(lazy_ref);
    bool caught_moved_ref = false;
    try {
        (void)RunTask(std::move(lazy_ref));
    } catch (const std::logic_error&) {
        caught_moved_ref = true;
    }
    if (!Check(caught_moved_ref,
               "co_await moved-from Task<int&> should throw logic_error")) {
        return false;
    }
    SelfMoveAssign(moved_ref, moved_ref);
    int& res_ref = RunTask(std::move(moved_ref));
    if (!Check(started && std::addressof(res_ref) == std::addressof(lazy_target) &&
                   res_ref == 77,
               "moved/self-assigned Task<int&> mismatch")) {
        return false;
    }

    bool discarded_started = false;
    {
        Task<int&> discarded_ref = LazyRefFlagTask(&discarded_started, lazy_target);
        (void)discarded_ref;
    }
    if (!Check(!discarded_started,
               "discarded Task<int&> must never execute")) {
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
    if (!TestReferenceSpecialization()) {
        return 1;
    }
    return 0;
}
