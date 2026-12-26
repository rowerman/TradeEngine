#include "te/rpc/event_loop_executor.h"

#include "te/coro/cancellation.h"
#include "te/net/event_loop.h"

#include <atomic>
#include <exception>
#include <latch>
#include <memory>
#include <optional>
#include <stdexcept>
#include <utility>

namespace te::rpc {

namespace {

void InvokeDropCallback(std::function<void()>& on_drop) noexcept {
    if (!on_drop) {
        return;
    }
    try {
        on_drop();
    } catch (...) {
    }
}

class DropGuard {
public:
    DropGuard(std::function<void()> task, std::function<void()> on_drop)
        : task_(std::move(task)), on_drop_(std::move(on_drop)) {}

    DropGuard(const DropGuard&) = delete;
    DropGuard& operator=(const DropGuard&) = delete;

    ~DropGuard() noexcept {
        if (executed_.exchange(true, std::memory_order_acq_rel)) {
            return;
        }
        InvokeDropCallback(on_drop_);
    }

    void operator()() {
        if (executed_.exchange(true, std::memory_order_acq_rel)) {
            return;
        }
        task_();
    }

private:
    std::atomic<bool> executed_{false};
    std::function<void()> task_;
    std::function<void()> on_drop_;
};

std::optional<te::net::TimerId> RunAfterWithGuard(
    const std::weak_ptr<LoopAlive>& weak_alive,
    double delay_seconds,
    te::net::TimerCallback cb,
    std::function<void()> on_drop) noexcept {
    std::shared_ptr<DropGuard> guard;
    try {
        guard = std::make_shared<DropGuard>(
            std::move(cb), std::move(on_drop));
    } catch (...) {
        return std::nullopt;
    }

    try {
        const auto alive = weak_alive.lock();
        if (!alive) {
            return std::nullopt;
        }
        const std::lock_guard lock(alive->mu);
        if (!alive->alive || alive->loop == nullptr) {
            return std::nullopt;
        }
        return alive->loop->RunAfter(
            delay_seconds, [guard]() mutable { (*guard)(); });
    } catch (...) {
        return std::nullopt;
    }
}

bool CancelTimerWithGuard(
    const std::weak_ptr<LoopAlive>& weak_alive,
    te::net::TimerId timer_id) noexcept {
    try {
        const auto alive = weak_alive.lock();
        if (!alive) {
            return false;
        }
        const std::lock_guard lock(alive->mu);
        if (!alive->alive || alive->loop == nullptr) {
            return false;
        }
        alive->loop->Cancel(timer_id);
        return true;
    } catch (...) {
        return false;
    }
}

}  // namespace

RpcError::RpcError(RpcStatus status)
    : std::runtime_error("RPC error: " + std::string(ToString(status))),
      status_(status) {}

RpcError::RpcError(RpcStatus status, const std::string& message)
    : std::runtime_error(message), status_(status) {}

EventLoopExecutor::EventLoopExecutor(te::net::EventLoop* loop)
    : state_(std::make_shared<LoopAlive>()) {
    if (loop == nullptr) {
        throw std::invalid_argument("EventLoopExecutor requires an EventLoop");
    }
    state_->loop = loop;
}

void EventLoopExecutor::Post(std::function<void()> task) {
    if (!task) {
        return;
    }

    const auto state = state_;
    const std::lock_guard lock(state->mu);
    if (!state->alive || state->loop == nullptr) {
        throw RpcError(RpcStatus::kLoopStopped);
    }
    state->loop->QueueInLoop(std::move(task));
}

bool EventLoopExecutor::TryPost(
    std::function<void()> task,
    std::function<void()> on_drop) noexcept {
    return TryPost(
        AliveToken(), std::move(task), std::move(on_drop));
}

bool EventLoopExecutor::TryPost(
    const std::weak_ptr<LoopAlive>& weak_alive,
    std::function<void()> task,
    std::function<void()> on_drop) noexcept {
    if (!task) {
        return true;
    }

    std::shared_ptr<DropGuard> guard;
    try {
        guard = std::make_shared<DropGuard>(
            std::move(task), std::move(on_drop));
    } catch (...) {
        InvokeDropCallback(on_drop);
        return false;
    }

    try {
        const auto alive = weak_alive.lock();
        if (!alive) {
            return false;
        }
        const std::lock_guard lock(alive->mu);
        if (!alive->alive || alive->loop == nullptr) {
            return false;
        }

        te::net::EventLoop::Functor wrapped =
            [guard]() mutable { (*guard)(); };
        alive->loop->QueueInLoop(std::move(wrapped));
        return true;
    } catch (...) {
        return false;
    }
}

void EventLoopExecutor::Invalidate() noexcept {
    try {
        const std::lock_guard lock(state_->mu);
        state_->alive = false;
        state_->loop = nullptr;
    } catch (...) {
    }
}

void EventLoopExecutor::ShutdownAndQuit() noexcept {
    std::shared_ptr<std::latch> queue_published;
    try {
        queue_published = std::make_shared<std::latch>(1);
    } catch (...) {
        try {
            const std::lock_guard lock(state_->mu);
            if (state_->alive && state_->loop != nullptr) {
                state_->loop->Quit();
                state_->alive = false;
                state_->loop = nullptr;
            }
        } catch (...) {
        }
        return;
    }

    try {
        {
            const std::lock_guard lock(state_->mu);
            if (!state_->alive || state_->loop == nullptr) {
                queue_published->count_down();
                return;
            }

            te::net::EventLoop* loop = state_->loop;
            try {
                loop->QueueInLoop([loop, queue_published]() {
                    queue_published->wait();
                    loop->Quit();
                });
            } catch (...) {
                loop->Quit();
            }
            state_->alive = false;
            state_->loop = nullptr;
        }
        queue_published->count_down();
    } catch (...) {
        queue_published->count_down();
    }
}

std::optional<te::net::TimerId> EventLoopExecutor::RunAfter(
    double delay_seconds,
    te::net::TimerCallback cb) noexcept {
    try {
        const auto state = state_;
        const std::lock_guard lock(state->mu);
        if (!state->alive || state->loop == nullptr) {
            return std::nullopt;
        }
        return state->loop->RunAfter(delay_seconds, std::move(cb));
    } catch (...) {
        return std::nullopt;
    }
}

bool EventLoopExecutor::CancelTimer(te::net::TimerId timer_id) noexcept {
    try {
        const auto state = state_;
        const std::lock_guard lock(state->mu);
        if (!state->alive || state->loop == nullptr) {
            return false;
        }
        state->loop->Cancel(timer_id);
        return true;
    } catch (...) {
        return false;
    }
}

bool EventLoopExecutor::IsInLoopThread() const noexcept {
    try {
        const auto state = state_;
        const std::lock_guard lock(state->mu);
        if (!state->alive || state->loop == nullptr) {
            return false;
        }
        return state->loop->IsInLoopThread();
    } catch (...) {
        return false;
    }
}

std::weak_ptr<LoopAlive> EventLoopExecutor::AliveToken() const noexcept {
    return state_;
}

bool EventLoopExecutor::IsAlive() const noexcept {
    try {
        const auto state = state_;
        const std::lock_guard lock(state->mu);
        return state->alive && state->loop != nullptr;
    } catch (...) {
        return false;
    }
}

namespace detail {

struct SleepState {
    std::weak_ptr<LoopAlive> alive;
    std::mutex mu;
    bool done{false};
    std::optional<te::net::TimerId> timer_id;
    std::coroutine_handle<> continuation;
    std::exception_ptr error;
    bool suspended{false};
};

}  // namespace detail

namespace {

using detail::SleepState;

void CompleteNormally(const std::shared_ptr<SleepState>& state) noexcept {
    std::coroutine_handle<> continuation;
    {
        const std::lock_guard lock(state->mu);
        if (state->done) {
            return;
        }
        state->done = true;
        state->timer_id.reset();
        if (state->suspended) {
            continuation = state->continuation;
            state->continuation = {};
        }
    }

    if (continuation) {
        continuation.resume();
    }
}

void FailAfterPostDrop(const std::shared_ptr<SleepState>& state) noexcept {
    std::coroutine_handle<> continuation;
    try {
        {
            const std::lock_guard lock(state->mu);
            if (state->done) {
                return;
            }
            state->done = true;
            state->error =
                std::make_exception_ptr(RpcError(RpcStatus::kLoopStopped));
            state->timer_id.reset();
            if (state->suspended) {
                continuation = state->continuation;
                state->continuation = {};
            }
        }
    } catch (...) {
        return;
    }

    if (continuation) {
        continuation.resume();
    }
}

void CompleteCancellation(const std::shared_ptr<SleepState>& state) noexcept {
    try {
        std::optional<te::net::TimerId> timer_id;
        std::coroutine_handle<> continuation;
        {
            const std::lock_guard lock(state->mu);
            if (state->done) {
                return;
            }
            state->done = true;
            state->error =
                std::make_exception_ptr(te::coro::OperationCancelled{});
            timer_id = state->timer_id;
            state->timer_id.reset();
            if (state->suspended) {
                continuation = state->continuation;
                state->continuation = {};
            }
        }

        if (timer_id) {
            (void)CancelTimerWithGuard(state->alive, *timer_id);
        }

        if (!continuation) {
            return;
        }

        (void)EventLoopExecutor::TryPost(
            state->alive,
            [continuation]() { continuation.resume(); },
            [continuation]() { continuation.resume(); });
    } catch (...) {
    }
}

}  // namespace

namespace detail {

class SleepStopCallback {
public:
    struct Handler {
        std::shared_ptr<SleepState> state;

        void operator()() const noexcept {
            CompleteCancellation(state);
        }
    };

    void Register(
        std::stop_token stop_token,
        std::shared_ptr<SleepState> state) {
        callback_.emplace(stop_token, Handler{std::move(state)});
    }

    void Reset() noexcept { callback_.reset(); }

private:
    std::optional<std::stop_callback<Handler>> callback_;
};

}  // namespace detail

TimerSleepAwaiter::TimerSleepAwaiter(
    std::weak_ptr<LoopAlive> alive,
    std::chrono::milliseconds duration,
    std::stop_token stop_token) noexcept
    : alive_(std::move(alive)),
      duration_(duration),
      stop_token_(std::move(stop_token)) {}

TimerSleepAwaiter::TimerSleepAwaiter(TimerSleepAwaiter&& other) noexcept
    : alive_(std::move(other.alive_)),
      duration_(other.duration_),
      stop_token_(std::move(other.stop_token_)),
      state_(std::move(other.state_)),
      stop_callback_(std::move(other.stop_callback_)) {}

TimerSleepAwaiter::~TimerSleepAwaiter() {
    if (stop_callback_) {
        stop_callback_->Reset();
    }
    if (!state_) {
        return;
    }

    std::optional<te::net::TimerId> timer_id;
    {
        const std::lock_guard lock(state_->mu);
        if (!state_->done) {
            state_->done = true;
            timer_id = state_->timer_id;
            state_->timer_id.reset();
        }
    }
    if (timer_id) {
        (void)CancelTimerWithGuard(state_->alive, *timer_id);
    }
}

bool TimerSleepAwaiter::await_suspend(
    std::coroutine_handle<> continuation) {
    state_ = std::make_shared<detail::SleepState>();
    state_->alive = alive_;
    {
        const std::lock_guard lock(state_->mu);
        state_->continuation = continuation;
    }

    if (stop_token_.stop_possible()) {
        stop_callback_ = std::make_unique<detail::SleepStopCallback>();
        stop_callback_->Register(stop_token_, state_);
    }

    if (duration_ <= std::chrono::milliseconds::zero()) {
        {
            const std::lock_guard lock(state_->mu);
            if (state_->done) {
                return false;
            }
        }

        const bool posted = EventLoopExecutor::TryPost(
            state_->alive,
            [state = state_]() { CompleteNormally(state); },
            [state = state_]() { FailAfterPostDrop(state); });

        const std::lock_guard lock(state_->mu);
        if (state_->done) {
            return false;
        }
        if (!posted) {
            state_->done = true;
            state_->error =
                std::make_exception_ptr(RpcError(RpcStatus::kLoopStopped));
            return false;
        }
        state_->suspended = true;
        return true;
    }

    {
        const std::lock_guard lock(state_->mu);
        if (state_->done) {
            return false;
        }
    }

    auto timer_id = RunAfterWithGuard(
        state_->alive,
        static_cast<double>(duration_.count()) / 1000.0,
        [state = state_]() { CompleteNormally(state); },
        [state = state_]() { FailAfterPostDrop(state); });

    {
        const std::lock_guard lock(state_->mu);
        if (!timer_id) {
            if (!state_->done) {
                state_->done = true;
                state_->error = std::make_exception_ptr(
                    RpcError(RpcStatus::kLoopStopped));
            }
            return false;
        }
        if (state_->done) {
            state_->continuation = {};
        } else {
            state_->timer_id = *timer_id;
            state_->suspended = true;
            return true;
        }
    }

    (void)CancelTimerWithGuard(state_->alive, *timer_id);
    return false;
}

void TimerSleepAwaiter::await_resume() {
    if (stop_callback_) {
        stop_callback_->Reset();
        stop_callback_.reset();
    }

    if (!state_) {
        if (stop_token_.stop_requested()) {
            throw te::coro::OperationCancelled{};
        }
        throw std::logic_error(
            "TimerSleepAwaiter resumed without a sleep state");
    }

    std::exception_ptr error;
    {
        const std::lock_guard lock(state_->mu);
        error = state_->error;
    }
    if (error) {
        std::rethrow_exception(error);
    }
}

TimerSleepAwaiter AsyncSleep(
    EventLoopExecutor& executor,
    std::chrono::milliseconds duration,
    std::stop_token stop_token) {
    return TimerSleepAwaiter{
        executor.AliveToken(), duration, std::move(stop_token)};
}

}  // namespace te::rpc
