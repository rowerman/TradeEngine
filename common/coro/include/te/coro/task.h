#pragma once

#include <cassert>
#include <coroutine>
#include <cstddef>
#include <exception>
#include <memory>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <variant>

// GCC at -O0 or under ASan/TSan may suppress tail-call optimization for
// symmetric transfer (`await_suspend` returning `std::coroutine_handle<>`).
// Enable a zero-allocation thread_local trampoline fallback automatically in
// those configurations; users may explicitly override with 0 or 1 (e.g., pass
// -DTE_CORO_USE_TRAMPOLINE=1 on -O1 builds if tail-call optimization is
// insufficient).
#ifndef TE_CORO_USE_TRAMPOLINE
#if defined(__has_feature)
#define TE_CORO_DETAIL_HAS_ASAN __has_feature(address_sanitizer)
#define TE_CORO_DETAIL_HAS_TSAN __has_feature(thread_sanitizer)
#else
#define TE_CORO_DETAIL_HAS_ASAN 0
#define TE_CORO_DETAIL_HAS_TSAN 0
#endif
#if !defined(__OPTIMIZE__) || defined(__SANITIZE_ADDRESS__) || \
    defined(__SANITIZE_THREAD__) || TE_CORO_DETAIL_HAS_ASAN || \
    TE_CORO_DETAIL_HAS_TSAN
#define TE_CORO_USE_TRAMPOLINE 1
#else
#define TE_CORO_USE_TRAMPOLINE 0
#endif
#undef TE_CORO_DETAIL_HAS_ASAN
#undef TE_CORO_DETAIL_HAS_TSAN
#endif

namespace te::coro {

template <typename T = void>
class Task;

namespace detail {

// Note: Coroutines resumed through Trampoline must not let exceptions escape
// `resume()` (Task guarantees this via `unhandled_exception() noexcept`).
class Trampoline {
public:
    static std::coroutine_handle<> Transfer(
        std::coroutine_handle<> target) noexcept {
#if TE_CORO_USE_TRAMPOLINE
        if (!target || target == std::noop_coroutine()) {
            return std::noop_coroutine();
        }
        auto& state = State();
        if (state.active) {
            if (state.Push(target)) {
                return std::noop_coroutine();
            }
            // Extremely unlikely overflow fallback (64+ simultaneous nested
            // transfers inside a single await_suspend step): resume directly
            // rather than dropping a continuation.
            return target;
        }
        state.active = true;
        struct ActiveGuard {
            bool& active;
            ~ActiveGuard() noexcept { active = false; }
        } guard{state.active};

        // Drain the first target directly, then loop through any subsequent
        // transfers enqueued while resuming.
        std::coroutine_handle<> current = target;
        while (current) {
            current.resume();
            current = state.Pop();
        }
        return std::noop_coroutine();
#else
        return target ? target : std::noop_coroutine();
#endif
    }

    // Optional helper for top-level drivers that explicitly want to launch a
    // coroutine inside the trampoline loop.
    static void Resume(std::coroutine_handle<> target) noexcept {
        if (!target || target == std::noop_coroutine() || target.done()) {
            return;
        }
#if TE_CORO_USE_TRAMPOLINE
        const auto fallback = Transfer(target);
        if (fallback && fallback != std::noop_coroutine()) {
            fallback.resume();
        }
#else
        target.resume();
#endif
    }

private:
#if TE_CORO_USE_TRAMPOLINE
    struct ThreadState {
        // Fixed ring buffer assuming at most 64 simultaneous nested transfers
        // inside a single `await_suspend` step (overflow falls back to direct
        // symmetric transfer return).
        static constexpr std::size_t kCapacity = 64;

        std::coroutine_handle<> queue[kCapacity]{};
        std::size_t head = 0;
        std::size_t tail = 0;
        std::size_t count = 0;
        bool active = false;

        bool Push(std::coroutine_handle<> handle) noexcept {
            if (count == kCapacity) {
                return false;
            }
            queue[tail] = handle;
            tail = (tail + 1) % kCapacity;
            ++count;
            return true;
        }

        std::coroutine_handle<> Pop() noexcept {
            if (count == 0) {
                return {};
            }
            const auto handle = queue[head];
            queue[head] = {};
            head = (head + 1) % kCapacity;
            --count;
            return handle;
        }
    };

    static ThreadState& State() noexcept {
        thread_local ThreadState state{};
        return state;
    }
#endif
};

class TaskPromiseBase {
public:
    struct FinalAwaiter {
        bool await_ready() const noexcept { return false; }

        template <typename Promise>
        std::coroutine_handle<> await_suspend(
            std::coroutine_handle<Promise> handle) const noexcept {
            return Trampoline::Transfer(handle.promise().continuation());
        }

        void await_resume() const noexcept {}
    };

    std::suspend_always initial_suspend() const noexcept { return {}; }
    FinalAwaiter final_suspend() const noexcept { return {}; }

    void SetContinuation(std::coroutine_handle<> continuation) noexcept {
        continuation_ = continuation;
    }

    std::coroutine_handle<> continuation() const noexcept {
        return continuation_;
    }

protected:
    ~TaskPromiseBase() = default;

private:
    std::coroutine_handle<> continuation_{};
};

template <typename Promise, typename ReturnT>
class TaskBase;

template <typename Promise, typename ReturnT>
class TaskAwaiter {
public:
    using handle_type = std::coroutine_handle<Promise>;

    TaskAwaiter(const TaskAwaiter&) = delete;
    TaskAwaiter& operator=(const TaskAwaiter&) = delete;
    TaskAwaiter(TaskAwaiter&& other) noexcept
        : handle_(std::exchange(other.handle_, {})),
          started_(std::exchange(other.started_, false)) {}
    TaskAwaiter& operator=(TaskAwaiter&&) = delete;

    ~TaskAwaiter() {
        assert((!started_ || (handle_ && handle_.done())) &&
               "Task destroyed while suspended in flight");
        if (handle_) {
            handle_.destroy();
        }
    }

    bool await_ready() const {
        if (!handle_) {
            throw std::logic_error(
                "Cannot co_await an empty or moved-from Task");
        }
        return handle_.done();
    }

    std::coroutine_handle<> await_suspend(
        std::coroutine_handle<> continuation) noexcept {
        handle_.promise().SetContinuation(continuation);
        started_ = true;
        return Trampoline::Transfer(handle_);
    }

    ReturnT await_resume() {
        if (!handle_) {
            throw std::logic_error(
                "Cannot resume an empty or moved-from Task");
        }
        struct DestroyGuard {
            handle_type& handle;
            bool& started;
            ~DestroyGuard() noexcept {
                if (handle) {
                    handle.destroy();
                    handle = {};
                    started = false;
                }
            }
        } guard{handle_, started_};
        return handle_.promise().ConsumeResult();
    }

private:
    friend class TaskBase<Promise, ReturnT>;

    TaskAwaiter(handle_type handle, bool started) noexcept
        : handle_(handle), started_(started) {}

    handle_type handle_{};
    bool started_ = false;
};

template <typename Promise, typename ReturnT>
class TaskBase {
public:
    using promise_type = Promise;
    using handle_type = std::coroutine_handle<promise_type>;
    using Awaiter = TaskAwaiter<promise_type, ReturnT>;

    TaskBase() noexcept = default;
    explicit TaskBase(handle_type handle) noexcept : handle_(handle) {}

    TaskBase(const TaskBase&) = delete;
    TaskBase& operator=(const TaskBase&) = delete;

    TaskBase(TaskBase&& other) noexcept
        : handle_(std::exchange(other.handle_, {})),
          started_(std::exchange(other.started_, false)) {}

    TaskBase& operator=(TaskBase&& other) noexcept {
        if (this != &other) {
            Destroy();
            handle_ = std::exchange(other.handle_, {});
            started_ = std::exchange(other.started_, false);
        }
        return *this;
    }

    Awaiter operator co_await() && noexcept {
        return Awaiter{std::exchange(handle_, {}),
                       std::exchange(started_, false)};
    }

    [[nodiscard]] bool valid() const noexcept {
        return static_cast<bool>(handle_);
    }

    // Returns true if the task has completed or has no active frame.
    [[nodiscard]] bool done() const noexcept {
        return !handle_ || handle_.done();
    }

protected:
    ~TaskBase() { Destroy(); }

    void Destroy() noexcept {
        assert((!started_ || (handle_ && handle_.done())) &&
               "Task destroyed while suspended in flight");
        if (handle_) {
            handle_.destroy();
            handle_ = {};
            started_ = false;
        }
    }

private:
    handle_type handle_{};
    bool started_ = false;
};

template <typename T>
class TaskValuePromise : public TaskPromiseBase {
public:
    Task<T> get_return_object() noexcept;

    // Take T by value so braced-init (`co_return {a, b}`) and move-only
    // values both work cleanly.
    void return_value(T value) noexcept(
        std::is_nothrow_move_constructible_v<T>) {
        result_.template emplace<1>(std::move(value));
    }

    void unhandled_exception() noexcept {
        result_.template emplace<2>(std::current_exception());
    }

    T ConsumeResult() {
        if (result_.index() == 2) {
            std::rethrow_exception(std::exchange(std::get<2>(result_), nullptr));
        }
        assert(result_.index() == 1 &&
               "Task completed without storing a result");
        return std::move(std::get<1>(result_));
    }

private:
    // Index-based access avoids ambiguity when T is std::monostate or
    // std::exception_ptr.
    std::variant<std::monostate, T, std::exception_ptr> result_{};
};

class TaskVoidPromise : public TaskPromiseBase {
public:
    Task<void> get_return_object() noexcept;

    void return_void() noexcept {}

    void unhandled_exception() noexcept {
        exception_ = std::current_exception();
    }

    void ConsumeResult() {
        if (exception_) {
            std::rethrow_exception(std::exchange(exception_, nullptr));
        }
    }

private:
    std::exception_ptr exception_{};
};

template <typename T>
class TaskRefPromise : public TaskPromiseBase {
public:
    Task<T&> get_return_object() noexcept;

    void return_value(T& value) noexcept { value_ = std::addressof(value); }

    // Reject prvalue/xvalue temporaries, including for `Task<const T&>`.
    void return_value(const std::remove_const_t<T>&&) = delete;

    void unhandled_exception() noexcept {
        exception_ = std::current_exception();
    }

    T& ConsumeResult() {
        if (exception_) {
            std::rethrow_exception(std::exchange(exception_, nullptr));
        }
        assert(value_ != nullptr &&
               "Task<T&> completed without storing a reference");
        return *value_;
    }

private:
    T* value_ = nullptr;
    std::exception_ptr exception_{};
};

}  // namespace detail

template <typename T>
class [[nodiscard]] Task
    : public detail::TaskBase<detail::TaskValuePromise<T>, T> {
    static_assert(!std::is_const_v<T>, "Task<const T> is not supported");
    static_assert(!std::is_reference_v<T>,
                  "Task<T&&> is not supported; use Task<T> or Task<T&>");

    using Base = detail::TaskBase<detail::TaskValuePromise<T>, T>;

public:
    using value_type = T;
    using promise_type = typename Base::promise_type;
    using handle_type = typename Base::handle_type;
    using Awaiter = typename Base::Awaiter;

    using Base::Base;
};

template <>
class [[nodiscard]] Task<void>
    : public detail::TaskBase<detail::TaskVoidPromise, void> {
    using Base = detail::TaskBase<detail::TaskVoidPromise, void>;

public:
    using value_type = void;
    using promise_type = typename Base::promise_type;
    using handle_type = typename Base::handle_type;
    using Awaiter = typename Base::Awaiter;

    using Base::Base;
};

// Note: `Task<const T&>` is intentionally allowed (`T` is `const U` here, so
// do not assert `!std::is_const_v<T>`). Returning a reference to a local
// variable inside the coroutine body remains undefined behavior in C++.
template <typename T>
class [[nodiscard]] Task<T&>
    : public detail::TaskBase<detail::TaskRefPromise<T>, T&> {
    static_assert(!std::is_reference_v<T>, "Task<T&> cannot collapse references");

    using Base = detail::TaskBase<detail::TaskRefPromise<T>, T&>;

public:
    using value_type = T&;
    using promise_type = typename Base::promise_type;
    using handle_type = typename Base::handle_type;
    using Awaiter = typename Base::Awaiter;

    using Base::Base;
};

namespace detail {

template <typename T>
inline Task<T> TaskValuePromise<T>::get_return_object() noexcept {
    return Task<T>{std::coroutine_handle<TaskValuePromise<T>>::from_promise(
        *this)};
}

inline Task<void> TaskVoidPromise::get_return_object() noexcept {
    return Task<void>{
        std::coroutine_handle<TaskVoidPromise>::from_promise(*this)};
}

template <typename T>
inline Task<T&> TaskRefPromise<T>::get_return_object() noexcept {
    return Task<T&>{
        std::coroutine_handle<TaskRefPromise<T>>::from_promise(*this)};
}

}  // namespace detail

}  // namespace te::coro
