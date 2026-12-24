#pragma once

#include <cassert>
#include <coroutine>
#include <exception>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <variant>

namespace te::coro {

namespace detail {

class TaskPromiseBase {
public:
    struct FinalAwaiter {
        bool await_ready() const noexcept { return false; }

        template <typename Promise>
        std::coroutine_handle<> await_suspend(
            std::coroutine_handle<Promise> handle) const noexcept {
            const auto continuation = handle.promise().continuation();
            return continuation ? continuation : std::noop_coroutine();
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
            return handle;
        }

        T await_resume() {
            if (!handle) {
                throw std::logic_error(
                    "Cannot resume an empty or moved-from Task");
            }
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
            return handle;
        }

        void await_resume() {
            if (!handle) {
                throw std::logic_error(
                    "Cannot resume an empty or moved-from Task");
            }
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
