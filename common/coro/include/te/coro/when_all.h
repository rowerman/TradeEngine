#pragma once

#include "te/coro/task.h"

#include <atomic>
#include <cassert>
#include <coroutine>
#include <cstddef>
#include <exception>
#include <functional>
#include <memory>
#include <stdexcept>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace te::coro {

/// Placeholder result type used for `Task<void>` slots in heterogeneous
/// `WhenAll(...)` tuples.
struct VoidResult {};

template <typename T>
struct WhenAllResult {
    using type = T;
};

template <>
struct WhenAllResult<void> {
    using type = VoidResult;
};

template <typename T>
struct WhenAllResult<T&> {
    using type = std::reference_wrapper<T>;
};

template <typename T>
using WhenAllResultT = typename WhenAllResult<T>::type;

namespace detail {

struct WhenAllControlBlock {
    // Initialized to N + 1 so fast children completing during the Start() loop
    // cannot wake the parent coroutine before all N children are launched.
    std::atomic<std::size_t> remaining;
    std::coroutine_handle<> continuation{};

    explicit WhenAllControlBlock(std::size_t count) noexcept
        : remaining(count + 1) {}
};

template <typename T>
struct WhenAllSlot {
    // Index-based access avoids ambiguity when T is std::monostate or
    // std::exception_ptr, and avoids requiring T to be default-constructible.
    std::variant<std::monostate, T, std::exception_ptr> value{};

    void SetValue(T v) noexcept(std::is_nothrow_move_constructible_v<T>) {
        value.template emplace<1>(std::move(v));
    }

    void SetError(std::exception_ptr ex) noexcept {
        value.template emplace<2>(std::move(ex));
    }

    void RethrowIfError() {
        if (value.index() == 2) {
            std::rethrow_exception(std::exchange(std::get<2>(value), nullptr));
        }
    }

    T ConsumeValue() {
        assert(value.index() == 1 &&
               "WhenAllSlot consumed without a stored value");
        return std::move(std::get<1>(value));
    }
};

template <>
struct WhenAllSlot<void> {
    std::exception_ptr error{};

    void SetError(std::exception_ptr ex) noexcept { error = std::move(ex); }

    void RethrowIfError() {
        if (error) {
            std::rethrow_exception(std::exchange(error, nullptr));
        }
    }

    VoidResult ConsumeValue() const noexcept { return VoidResult{}; }
};

template <typename T>
struct WhenAllSlot<T&> {
    std::variant<std::monostate, T*, std::exception_ptr> value{};

    void SetValue(T& v) noexcept {
        value.template emplace<1>(std::addressof(v));
    }

    void SetError(std::exception_ptr ex) noexcept {
        value.template emplace<2>(std::move(ex));
    }

    void RethrowIfError() {
        if (value.index() == 2) {
            std::rethrow_exception(std::exchange(std::get<2>(value), nullptr));
        }
    }

    std::reference_wrapper<T> ConsumeValue() {
        assert(value.index() == 1 &&
               "WhenAllSlot<T&> consumed without a stored reference");
        T* ptr = std::get<1>(value);
        assert(ptr != nullptr && "WhenAllSlot<T&> stored null pointer");
        return std::ref(*ptr);
    }
};

class WhenAllChildTask {
public:
    struct promise_type {
        struct FinalAwaiter {
            bool await_ready() const noexcept { return false; }

            std::coroutine_handle<> await_suspend(
                std::coroutine_handle<promise_type> h) const noexcept {
                // Capture control pointer BEFORE destroying this coroutine
                // frame. Once remaining reaches 0, the parent may resume and
                // destroy the control block (and slots) immediately.
                WhenAllControlBlock* control = h.promise().control_;
                assert(control != nullptr &&
                       "WhenAllChildTask completed without a control block");

                // Self-destroy before decrementing remaining so that resuming
                // the parent synchronously (e.g., via Trampoline on a worker
                // thread) never destroys a frame still executing await_suspend.
                h.destroy();

                // Never touch `h`, `h.promise()`, or `this` after `h.destroy()`.
                if (control->remaining.fetch_sub(1, std::memory_order_acq_rel) ==
                    1) {
                    return Trampoline::Transfer(control->continuation);
                }
                return std::noop_coroutine();
            }

            void await_resume() const noexcept {}
        };

        WhenAllChildTask get_return_object() noexcept {
            return WhenAllChildTask{
                std::coroutine_handle<promise_type>::from_promise(*this)};
        }

        std::suspend_always initial_suspend() const noexcept { return {}; }
        FinalAwaiter final_suspend() const noexcept { return {}; }
        void return_void() const noexcept {}

        void unhandled_exception() noexcept {
            // MakeWhenAllChild catches all exceptions into its slot.
            assert(false && "Unexpected uncaught exception in WhenAllChildTask");
            std::terminate();
        }

        WhenAllControlBlock* control_ = nullptr;
    };

    using handle_type = std::coroutine_handle<promise_type>;

    WhenAllChildTask() noexcept = default;
    explicit WhenAllChildTask(handle_type handle) noexcept : handle_(handle) {}

    WhenAllChildTask(const WhenAllChildTask&) = delete;
    WhenAllChildTask& operator=(const WhenAllChildTask&) = delete;

    WhenAllChildTask(WhenAllChildTask&& other) noexcept
        : handle_(std::exchange(other.handle_, {})) {}

    WhenAllChildTask& operator=(WhenAllChildTask&& other) noexcept {
        if (this != &other) {
            if (handle_) {
                handle_.destroy();
            }
            handle_ = std::exchange(other.handle_, {});
        }
        return *this;
    }

    ~WhenAllChildTask() {
        // Only destroys if never started. Once Start() transfers ownership,
        // the coroutine destroys itself in FinalAwaiter::await_suspend().
        if (handle_) {
            handle_.destroy();
        }
    }

    void Start(WhenAllControlBlock& control) noexcept {
        assert(handle_ && "WhenAllChildTask::Start called on empty handle");
        handle_type h = std::exchange(handle_, {});
        h.promise().control_ = &control;
        Trampoline::Resume(h);
    }

private:
    handle_type handle_{};
};

// Take `Task` by value so it is move-constructed into the child coroutine
// frame before returning (safe even when Trampoline defers initial resume).
template <typename T>
inline WhenAllChildTask MakeWhenAllChild(Task<T> task, WhenAllSlot<T>* slot) {
    try {
        slot->SetValue(co_await std::move(task));
    } catch (...) {
        slot->SetError(std::current_exception());
    }
}

inline WhenAllChildTask MakeWhenAllChild(Task<void> task,
                                         WhenAllSlot<void>* slot) {
    try {
        co_await std::move(task);
    } catch (...) {
        slot->SetError(std::current_exception());
    }
}

template <typename T>
inline WhenAllChildTask MakeWhenAllChild(Task<T&> task, WhenAllSlot<T&>* slot) {
    try {
        T& ref = co_await std::move(task);
        slot->SetValue(ref);
    } catch (...) {
        slot->SetError(std::current_exception());
    }
}

template <typename T>
inline void ValidateWhenAllTask(const Task<T>& task) {
    if (!task.valid() || task.done()) {
        throw std::logic_error(
            "Cannot pass an empty, moved-from, or completed Task to WhenAll");
    }
}

template <typename... Ts>
class WhenAllTupleAwaiter {
    template <typename>
    using ChildFor = WhenAllChildTask;

public:
    explicit WhenAllTupleAwaiter(Task<Ts>&&... tasks)
        : WhenAllTupleAwaiter(std::index_sequence_for<Ts...>{},
                              std::move(tasks)...) {}

    WhenAllTupleAwaiter(const WhenAllTupleAwaiter&) = delete;
    WhenAllTupleAwaiter& operator=(const WhenAllTupleAwaiter&) = delete;
    WhenAllTupleAwaiter(WhenAllTupleAwaiter&&) = delete;
    WhenAllTupleAwaiter& operator=(WhenAllTupleAwaiter&&) = delete;

    bool await_ready() const noexcept { return false; }

    bool await_suspend(std::coroutine_handle<> continuation) noexcept {
        control_.continuation = continuation;
        StartAll(std::index_sequence_for<Ts...>{});
        return control_.remaining.fetch_sub(1, std::memory_order_acq_rel) != 1;
    }

    std::tuple<WhenAllResultT<Ts>...> await_resume() {
        return ConsumeAll(std::index_sequence_for<Ts...>{});
    }

private:
    template <std::size_t... Is>
    WhenAllTupleAwaiter(std::index_sequence<Is...>, Task<Ts>&&... tasks)
        : control_(sizeof...(Ts)),
          slots_{},
          children_{
              MakeWhenAllChild(std::move(tasks), &std::get<Is>(slots_))...} {}

    template <std::size_t... Is>
    void StartAll(std::index_sequence<Is...>) noexcept {
        (std::get<Is>(children_).Start(control_), ...);
    }

    template <std::size_t... Is>
    std::tuple<WhenAllResultT<Ts>...> ConsumeAll(std::index_sequence<Is...>) {
        // Check errors in deterministic input index order after all children
        // have finished.
        (std::get<Is>(slots_).RethrowIfError(), ...);
        // Use direct-list-init so std::reference_wrapper<T> is preserved.
        return std::tuple<WhenAllResultT<Ts>...>{
            std::get<Is>(slots_).ConsumeValue()...};
    }

    WhenAllControlBlock control_;
    std::tuple<WhenAllSlot<Ts>...> slots_{};
    std::tuple<ChildFor<Ts>...> children_;
};

template <typename T>
class WhenAllVectorAwaiter {
public:
    using ResultType =
        std::conditional_t<std::is_void_v<T>, void,
                           std::vector<WhenAllResultT<T>>>;

    explicit WhenAllVectorAwaiter(std::vector<Task<T>> tasks)
        : control_(tasks.size()), slots_(tasks.size()) {
        children_.reserve(tasks.size());
        for (std::size_t i = 0; i < tasks.size(); ++i) {
            children_.push_back(
                MakeWhenAllChild(std::move(tasks[i]), &slots_[i]));
        }
    }

    WhenAllVectorAwaiter(const WhenAllVectorAwaiter&) = delete;
    WhenAllVectorAwaiter& operator=(const WhenAllVectorAwaiter&) = delete;
    WhenAllVectorAwaiter(WhenAllVectorAwaiter&&) = delete;
    WhenAllVectorAwaiter& operator=(WhenAllVectorAwaiter&&) = delete;

    bool await_ready() const noexcept { return false; }

    bool await_suspend(std::coroutine_handle<> continuation) noexcept {
        control_.continuation = continuation;
        for (auto& child : children_) {
            child.Start(control_);
        }
        return control_.remaining.fetch_sub(1, std::memory_order_acq_rel) != 1;
    }

    ResultType await_resume() {
        for (auto& slot : slots_) {
            slot.RethrowIfError();
        }
        if constexpr (!std::is_void_v<T>) {
            std::vector<WhenAllResultT<T>> results;
            results.reserve(slots_.size());
            for (auto& slot : slots_) {
                results.emplace_back(slot.ConsumeValue());
            }
            return results;
        }
    }

private:
    WhenAllControlBlock control_;
    std::vector<WhenAllSlot<T>> slots_;
    std::vector<WhenAllChildTask> children_;
};

// Move tasks into coroutine value parameters immediately so callers passing
// temporaries do not dangle when the returned Task is awaited later.
template <typename... Ts>
inline Task<std::tuple<WhenAllResultT<Ts>...>> WhenAllTupleImpl(
    Task<Ts>... tasks) {
    co_return co_await WhenAllTupleAwaiter<Ts...>{std::move(tasks)...};
}

template <typename T>
inline Task<std::conditional_t<std::is_void_v<T>, void,
                               std::vector<WhenAllResultT<T>>>>
WhenAllVectorImpl(std::vector<Task<T>> tasks) {
    if constexpr (std::is_void_v<T>) {
        co_await WhenAllVectorAwaiter<T>{std::move(tasks)};
    } else {
        co_return co_await WhenAllVectorAwaiter<T>{std::move(tasks)};
    }
}

template <typename T>
inline Task<std::vector<WhenAllResultT<T>>> MakeEmptyVectorResultTask() {
    co_return std::vector<WhenAllResultT<T>>{};
}

inline Task<void> MakeEmptyVoidResultTask() {
    co_return;
}

}  // namespace detail

/// Zero-argument `WhenAll()` returning an empty tuple.
[[nodiscard]] inline Task<std::tuple<>> WhenAll() {
    co_return std::tuple<>{};
}

/// Concurrently awaits all heterogeneous `tasks` and returns their results as
/// a tuple (`void` maps to `VoidResult{}`, `T&` maps to
/// `std::reference_wrapper<T>`).
///
/// Exception contract: all child tasks are awaited to completion before
/// resuming the caller; the first exception in input argument order is then
/// rethrown.
///
/// Throws `std::logic_error` (before starting any child task) if any input
/// task is empty, moved-from, or already completed.
template <typename... Ts>
requires(sizeof...(Ts) > 0)
[[nodiscard]] Task<std::tuple<WhenAllResultT<Ts>...>> WhenAll(
    Task<Ts>&&... tasks) {
    (detail::ValidateWhenAllTask(tasks), ...);
    return detail::WhenAllTupleImpl<Ts...>(std::move(tasks)...);
}

/// Concurrently awaits all homogeneous `tasks` and returns their results in
/// input order (`Task<void>` returns `Task<void>`, `Task<T&>` returns
/// `Task<std::vector<std::reference_wrapper<T>>>`). An empty vector short-
/// circuits and returns immediately.
///
/// Exception contract: all child tasks are awaited to completion before
/// resuming the caller; the first exception in input vector order is then
/// rethrown.
///
/// Throws `std::logic_error` (before starting any child task) if any input
/// task is empty, moved-from, or already completed.
template <typename T>
[[nodiscard]] Task<std::conditional_t<std::is_void_v<T>, void,
                                      std::vector<WhenAllResultT<T>>>>
WhenAll(std::vector<Task<T>> tasks) {
    if (tasks.empty()) {
        if constexpr (std::is_void_v<T>) {
            return detail::MakeEmptyVoidResultTask();
        } else {
            return detail::MakeEmptyVectorResultTask<T>();
        }
    }
    for (const auto& task : tasks) {
        detail::ValidateWhenAllTask(task);
    }
    return detail::WhenAllVectorImpl<T>(std::move(tasks));
}

}  // namespace te::coro
