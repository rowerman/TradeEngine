#pragma once

#include "te/coro/executor.h"
#include "te/net/callbacks.h"
#include "te/net/timer_id.h"
#include "te/rpc/types.h"

#include <chrono>
#include <coroutine>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <string>

namespace te::net {
class EventLoop;
}

namespace te::rpc {

class RpcError : public std::runtime_error {
public:
    explicit RpcError(RpcStatus status);
    RpcError(RpcStatus status, const std::string& message);

    [[nodiscard]] RpcStatus status() const noexcept { return status_; }

private:
    RpcStatus status_;
};

struct LoopAlive {
    std::mutex mu;
    bool alive{true};
    te::net::EventLoop* loop{nullptr};
};

// Adapts an EventLoop to the coroutine executor interface. ShutdownAndQuit()
// is asynchronous: callers must call ShutdownAndQuit() or Invalidate() before
// destroying the EventLoop. Tasks and timers that remain queued when the loop
// is destroyed are dropped.
class EventLoopExecutor final : public te::coro::Executor {
public:
    explicit EventLoopExecutor(te::net::EventLoop* loop);

    void Post(std::function<void()> task) override;

    [[nodiscard]] bool TryPost(
        std::function<void()> task,
        std::function<void()> on_drop = {}) noexcept;

    [[nodiscard]] static bool TryPost(
        const std::weak_ptr<LoopAlive>& weak_alive,
        std::function<void()> task,
        std::function<void()> on_drop = {}) noexcept;

    void Invalidate() noexcept;
    void ShutdownAndQuit() noexcept;

    [[nodiscard]] std::optional<te::net::TimerId> RunAfter(
        double delay_seconds,
        te::net::TimerCallback cb) noexcept;

    [[nodiscard]] bool CancelTimer(te::net::TimerId timer_id) noexcept;
    [[nodiscard]] bool IsInLoopThread() const noexcept;

    [[nodiscard]] std::weak_ptr<LoopAlive> AliveToken() const noexcept;
    [[nodiscard]] bool IsAlive() const noexcept;

private:
    std::shared_ptr<LoopAlive> state_;
};

namespace detail {
struct SleepState;
class SleepStopCallback;
}  // namespace detail

class TimerSleepAwaiter {
public:
    TimerSleepAwaiter(TimerSleepAwaiter&& other) noexcept;
    TimerSleepAwaiter& operator=(TimerSleepAwaiter&&) = delete;
    TimerSleepAwaiter(const TimerSleepAwaiter&) = delete;
    TimerSleepAwaiter& operator=(const TimerSleepAwaiter&) = delete;
    ~TimerSleepAwaiter();

    [[nodiscard]] bool await_ready() const noexcept {
        return stop_token_.stop_requested();
    }

    bool await_suspend(std::coroutine_handle<> continuation);
    void await_resume();

private:
    friend TimerSleepAwaiter AsyncSleep(
        EventLoopExecutor& executor,
        std::chrono::milliseconds duration,
        std::stop_token stop_token);

    TimerSleepAwaiter(
        std::weak_ptr<LoopAlive> alive,
        std::chrono::milliseconds duration,
        std::stop_token stop_token) noexcept;

    std::weak_ptr<LoopAlive> alive_;
    std::chrono::milliseconds duration_;
    std::stop_token stop_token_;
    std::shared_ptr<detail::SleepState> state_;
    std::unique_ptr<detail::SleepStopCallback> stop_callback_;
};

[[nodiscard]] TimerSleepAwaiter AsyncSleep(
    EventLoopExecutor& executor,
    std::chrono::milliseconds duration,
    std::stop_token stop_token = {});

}  // namespace te::rpc
