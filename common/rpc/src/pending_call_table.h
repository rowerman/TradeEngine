#pragma once

#include "te/coro/callback_awaiter.h"
#include "te/rpc/event_loop_executor.h"

#include <chrono>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <stop_token>
#include <string>

namespace te::rpc {

struct RpcResponse {
    RpcStatus status{RpcStatus::kOk};
    std::string payload{};
};

class CallState;

namespace detail {
struct TableState;
}

class PendingCallTable final {
public:
    explicit PendingCallTable(EventLoopExecutor& executor);
    ~PendingCallTable() noexcept;

    PendingCallTable(const PendingCallTable&) = delete;
    PendingCallTable& operator=(const PendingCallTable&) = delete;

    [[nodiscard]] std::shared_ptr<CallState> Register(
        std::uint64_t req_id,
        te::coro::Callback<RpcResponse> cb,
        std::chrono::milliseconds timeout);

    [[nodiscard]] bool CompleteResponse(
        std::uint64_t req_id,
        RpcResponse response);
    [[nodiscard]] bool CompleteError(
        std::uint64_t req_id,
        RpcStatus status);
    [[nodiscard]] bool Cancel(std::uint64_t req_id);

    [[nodiscard]] std::size_t FailAll(RpcStatus status);
    [[nodiscard]] std::size_t Size() const noexcept;

private:
    friend class PendingCallAwaiter;

    std::shared_ptr<detail::TableState> state_;
};

class PendingCallAwaiter {
public:
    // timeout <= 0ms disables the timer. Once suspended, the call must complete
    // or be cancelled before the awaiter's coroutine frame is destroyed; the
    // table does not own the coroutine frame.
    PendingCallAwaiter(
        PendingCallTable& table,
        std::uint64_t req_id,
        std::chrono::milliseconds timeout,
        std::stop_token stop_token,
        std::function<void()> start_send_fn);
    ~PendingCallAwaiter();

    PendingCallAwaiter(const PendingCallAwaiter&) = delete;
    PendingCallAwaiter& operator=(const PendingCallAwaiter&) = delete;
    PendingCallAwaiter(PendingCallAwaiter&&) noexcept;
    PendingCallAwaiter& operator=(PendingCallAwaiter&&) noexcept;

    [[nodiscard]] bool await_ready() const noexcept;
    [[nodiscard]] bool await_suspend(std::coroutine_handle<> continuation);
    [[nodiscard]] RpcResponse await_resume();

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

[[nodiscard]] PendingCallAwaiter AwaitCall(
    PendingCallTable& table,
    std::uint64_t req_id,
    std::chrono::milliseconds timeout,
    std::stop_token stop_token = {},
    std::function<void()> start_send_fn = {});

}  // namespace te::rpc

