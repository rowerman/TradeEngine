#pragma once

#include "te/coro/task.h"

#include <cassert>
#include <condition_variable>
#include <coroutine>
#include <exception>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <variant>

namespace te::coro {

namespace detail {

class SyncWaitEvent {
public:
    void Set() noexcept {
        std::lock_guard<std::mutex> lock(mu_);
        notified_ = true;
        // Notify while holding the lock so Set() completes before Wait()
        // returns and the caller destroys this stack-allocated SyncWaitEvent.
        cv_.notify_one();
    }

    void Wait() noexcept {
        std::unique_lock<std::mutex> lock(mu_);
        cv_.wait(lock, [this] { return notified_; });
    }

private:
    std::mutex mu_;
    std::condition_variable cv_;
    bool notified_ = false;
};

class SyncWaitPromiseBase {
public:
    struct FinalAwaiter {
        bool await_ready() const noexcept { return false; }

        template <typename Promise>
        std::coroutine_handle<> await_suspend(
            std::coroutine_handle<Promise> handle) const noexcept {
            // Capture the event pointer before signaling. Once Set() executes,
            // the waiting thread may wake up, consume the result, and destroy
            // the coroutine frame (including this promise).
            SyncWaitEvent* event = handle.promise().event_;
            assert(event != nullptr &&
                   "SyncWaitTask completed without an attached SyncWaitEvent");
            event->Set();
            return std::noop_coroutine();
        }

        void await_resume() const noexcept {}
    };

    std::suspend_always initial_suspend() const noexcept { return {}; }
    FinalAwaiter final_suspend() const noexcept { return {}; }

    void SetEvent(SyncWaitEvent* event) noexcept { event_ = event; }

protected:
    ~SyncWaitPromiseBase() = default;

private:
    SyncWaitEvent* event_ = nullptr;
};

template <typename T>
class SyncWaitTask;

template <typename T>
class SyncWaitPromise : public SyncWaitPromiseBase {
public:
    SyncWaitTask<T> get_return_object() noexcept;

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
               "SyncWaitTask completed without storing a result");
        return std::move(std::get<1>(result_));
    }

private:
    // Index-based access avoids ambiguity when T is std::monostate or
    // std::exception_ptr.
    std::variant<std::monostate, T, std::exception_ptr> result_{};
};

template <>
class SyncWaitPromise<void> : public SyncWaitPromiseBase {
public:
    SyncWaitTask<void> get_return_object() noexcept;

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
class SyncWaitPromise<T&> : public SyncWaitPromiseBase {
public:
    SyncWaitTask<T&> get_return_object() noexcept;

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
               "SyncWaitTask<T&> completed without storing a reference");
        return *value_;
    }

private:
    T* value_ = nullptr;
    std::exception_ptr exception_{};
};

template <typename T>
class SyncWaitTask {
public:
    using promise_type = SyncWaitPromise<T>;
    using handle_type = std::coroutine_handle<promise_type>;

    explicit SyncWaitTask(handle_type handle) noexcept : handle_(handle) {}

    SyncWaitTask(const SyncWaitTask&) = delete;
    SyncWaitTask& operator=(const SyncWaitTask&) = delete;

    SyncWaitTask(SyncWaitTask&& other) noexcept
        : handle_(std::exchange(other.handle_, {})),
          started_(std::exchange(other.started_, false)) {}

    SyncWaitTask& operator=(SyncWaitTask&& other) noexcept {
        if (this != &other) {
            Destroy();
            handle_ = std::exchange(other.handle_, {});
            started_ = std::exchange(other.started_, false);
        }
        return *this;
    }

    ~SyncWaitTask() { Destroy(); }

    void Start(SyncWaitEvent& event) {
        assert(handle_ && !started_ &&
               "SyncWaitTask must be valid and not previously started");
        handle_.promise().SetEvent(&event);
        started_ = true;
        Trampoline::Resume(handle_);
    }

    T Result() {
        assert(handle_ && handle_.done() &&
               "SyncWaitTask result accessed before completion");
        return handle_.promise().ConsumeResult();
    }

private:
    void Destroy() noexcept {
        assert((!started_ || (handle_ && handle_.done())) &&
               "SyncWaitTask destroyed while suspended in flight");
        if (handle_) {
            handle_.destroy();
            handle_ = {};
            started_ = false;
        }
    }

    handle_type handle_{};
    bool started_ = false;
};

template <typename T>
inline SyncWaitTask<T> SyncWaitPromise<T>::get_return_object() noexcept {
    return SyncWaitTask<T>{
        std::coroutine_handle<SyncWaitPromise<T>>::from_promise(*this)};
}

inline SyncWaitTask<void> SyncWaitPromise<void>::get_return_object() noexcept {
    return SyncWaitTask<void>{
        std::coroutine_handle<SyncWaitPromise<void>>::from_promise(*this)};
}

template <typename T>
inline SyncWaitTask<T&> SyncWaitPromise<T&>::get_return_object() noexcept {
    return SyncWaitTask<T&>{
        std::coroutine_handle<SyncWaitPromise<T&>>::from_promise(*this)};
}

template <typename T>
requires(!std::is_void_v<T> && !std::is_reference_v<T>)
inline SyncWaitTask<T> MakeSyncWaitTask(Task<T>&& task) {
    co_return co_await std::move(task);
}

inline SyncWaitTask<void> MakeSyncWaitTask(Task<void>&& task) {
    co_await std::move(task);
}

template <typename T>
inline SyncWaitTask<T&> MakeSyncWaitTask(Task<T&>&& task) {
    co_return co_await std::move(task);
}

inline bool& CurrentThreadInPoolFlag() noexcept {
    thread_local bool in_pool = false;
    return in_pool;
}

}  // namespace detail

/// Blocks the calling thread until `task` completes, then returns its value
/// (or reference) or rethrows its uncaught exception.
///
/// Throws `std::logic_error` if `task` is empty, moved from, or already done.
///
/// WARNING: Do NOT call `SyncWait` from a `ThreadPoolExecutor` worker thread,
/// a single-threaded `EventLoop` thread, or inside an active coroutine
/// (`Trampoline` loop) on the same thread. Doing so can cause thread-pool
/// starvation, self-deadlock, or re-entrant trampoline disruption.
template <typename T>
T SyncWait(Task<T>&& task) {
    assert(!detail::CurrentThreadInPoolFlag() &&
           "SyncWait must not be called on a ThreadPoolExecutor worker thread");
    if (!task.valid() || task.done()) {
        throw std::logic_error(
            "Cannot SyncWait on an empty, moved-from, or completed Task");
    }
    detail::SyncWaitEvent event;
    auto sync_task = detail::MakeSyncWaitTask(std::move(task));
    sync_task.Start(event);
    event.Wait();
    return sync_task.Result();
}

}  // namespace te::coro
