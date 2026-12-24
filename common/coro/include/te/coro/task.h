#pragma once

#include <cassert>
#include <coroutine>
#include <cstddef>
#include <exception>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <variant>

// GCC at -O0 or under ASan/TSan may suppress tail-call optimization for
// symmetric transfer (`await_suspend` returning `std::coroutine_handle<>`).
// Enable a zero-allocation thread_local trampoline fallback automatically in
// those configurations; users may explicitly override with 0 or 1.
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

namespace detail {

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
    static void Resume(std::coroutine_handle<> target) {
        if (!target || target.done()) {
            return;
        }
#if TE_CORO_USE_TRAMPOLINE
        (void)Transfer(target);
#else
        target.resume();
#endif
    }

private:
#if TE_CORO_USE_TRAMPOLINE
    struct ThreadState {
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

}  // namespace detail

template <typename T = void>
class [[nodiscard]] Task {
    static_assert(!std::is_const_v<T>, "Task<const T> is not supported");
    static_assert(!std::is_reference_v<T>,
                  "Task<T&> specialization is not implemented yet");

public:
    class promise_type : public detail::TaskPromiseBase {
    public:
        Task get_return_object() noexcept {
            return Task{std::coroutine_handle<promise_type>::from_promise(*this)};
        }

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
                std::rethrow_exception(std::move(std::get<2>(result_)));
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

    using value_type = T;
    using handle_type = std::coroutine_handle<promise_type>;

    struct Awaiter {
        handle_type handle{};
        bool started = false;

        Awaiter(handle_type h, bool s) noexcept : handle(h), started(s) {}
        Awaiter(const Awaiter&) = delete;
        Awaiter& operator=(const Awaiter&) = delete;
        Awaiter(Awaiter&& other) noexcept
            : handle(std::exchange(other.handle, {})),
              started(std::exchange(other.started, false)) {}
        Awaiter& operator=(Awaiter&&) = delete;

        ~Awaiter() {
            assert((!started || (handle && handle.done())) &&
                   "Task destroyed while suspended in flight");
            if (handle) {
                handle.destroy();
            }
        }

        bool await_ready() const {
            if (!handle) {
                throw std::logic_error(
                    "Cannot co_await an empty or moved-from Task");
            }
            return handle.done();
        }

        std::coroutine_handle<> await_suspend(
            std::coroutine_handle<> continuation) noexcept {
            handle.promise().SetContinuation(continuation);
            started = true;
            return detail::Trampoline::Transfer(handle);
        }

        T await_resume() {
            if (!handle) {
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
            } guard{handle, started};
            return handle.promise().ConsumeResult();
        }
    };

    Task() noexcept = default;
    explicit Task(handle_type handle) noexcept : handle_(handle) {}

    Task(const Task&) = delete;
    Task& operator=(const Task&) = delete;

    Task(Task&& other) noexcept
        : handle_(std::exchange(other.handle_, {})),
          started_(std::exchange(other.started_, false)) {}

    Task& operator=(Task&& other) noexcept {
        if (this != &other) {
            Destroy();
            handle_ = std::exchange(other.handle_, {});
            started_ = std::exchange(other.started_, false);
        }
        return *this;
    }

    ~Task() { Destroy(); }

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

private:
    void Destroy() noexcept {
        assert((!started_ || (handle_ && handle_.done())) &&
               "Task destroyed while suspended in flight");
        if (handle_) {
            handle_.destroy();
            handle_ = {};
            started_ = false;
        }
    }

    handle_type handle_{};
    bool started_ = false;
};

template <>
class [[nodiscard]] Task<void> {
public:
    class promise_type : public detail::TaskPromiseBase {
    public:
        Task get_return_object() noexcept {
            return Task{std::coroutine_handle<promise_type>::from_promise(*this)};
        }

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

    using value_type = void;
    using handle_type = std::coroutine_handle<promise_type>;

    struct Awaiter {
        handle_type handle{};
        bool started = false;

        Awaiter(handle_type h, bool s) noexcept : handle(h), started(s) {}
        Awaiter(const Awaiter&) = delete;
        Awaiter& operator=(const Awaiter&) = delete;
        Awaiter(Awaiter&& other) noexcept
            : handle(std::exchange(other.handle, {})),
              started(std::exchange(other.started, false)) {}
        Awaiter& operator=(Awaiter&&) = delete;

        ~Awaiter() {
            assert((!started || (handle && handle.done())) &&
                   "Task destroyed while suspended in flight");
            if (handle) {
                handle.destroy();
            }
        }

        bool await_ready() const {
            if (!handle) {
                throw std::logic_error(
                    "Cannot co_await an empty or moved-from Task");
            }
            return handle.done();
        }

        std::coroutine_handle<> await_suspend(
            std::coroutine_handle<> continuation) noexcept {
            handle.promise().SetContinuation(continuation);
            started = true;
            return detail::Trampoline::Transfer(handle);
        }

        void await_resume() {
            if (!handle) {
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
            } guard{handle, started};
            handle.promise().ConsumeResult();
        }
    };

    Task() noexcept = default;
    explicit Task(handle_type handle) noexcept : handle_(handle) {}

    Task(const Task&) = delete;
    Task& operator=(const Task&) = delete;

    Task(Task&& other) noexcept
        : handle_(std::exchange(other.handle_, {})),
          started_(std::exchange(other.started_, false)) {}

    Task& operator=(Task&& other) noexcept {
        if (this != &other) {
            Destroy();
            handle_ = std::exchange(other.handle_, {});
            started_ = std::exchange(other.started_, false);
        }
        return *this;
    }

    ~Task() { Destroy(); }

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

private:
    void Destroy() noexcept {
        assert((!started_ || (handle_ && handle_.done())) &&
               "Task destroyed while suspended in flight");
        if (handle_) {
            handle_.destroy();
            handle_ = {};
            started_ = false;
        }
    }

    handle_type handle_{};
    bool started_ = false;
};

}  // namespace te::coro
