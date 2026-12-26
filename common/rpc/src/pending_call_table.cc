#include "pending_call_table.h"

#include "te/coro/cancellation.h"
#include "te/net/event_loop.h"

#include <array>
#include <atomic>
#include <exception>
#include <mutex>
#include <optional>
#include <stop_token>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace te::rpc {

class CallState final {
public:
    CallState(
        std::weak_ptr<LoopAlive> loop_alive,
        te::coro::Callback<RpcResponse> callback,
        std::uint64_t request_id)
        : loop_alive(std::move(loop_alive)),
          cb(std::move(callback)),
          req_id(request_id),
          timer_handled(std::make_shared<std::atomic<bool>>(false)) {}

    std::weak_ptr<LoopAlive> loop_alive;
    te::coro::Callback<RpcResponse> cb;
    std::atomic<bool> completed{false};
    std::uint64_t req_id{0};
    std::optional<RpcResponse> outcome_response;
    std::exception_ptr outcome_error;
    std::optional<te::net::TimerId> timer_id;
    std::shared_ptr<std::atomic<bool>> timer_handled;
    std::mutex timer_mu;
};

static_assert(
    sizeof(std::shared_ptr<CallState>) <= 16,
    "CallState control blocks must fit the standard std::function SBO");

namespace detail {

struct TableState {
    explicit TableState(std::weak_ptr<LoopAlive> alive)
        : loop_alive(std::move(alive)) {}

    std::weak_ptr<LoopAlive> loop_alive;
    mutable std::mutex mu;
    std::unordered_map<std::uint64_t, std::shared_ptr<CallState>> pending;
    bool closed{false};
};

}  // namespace detail

namespace {

std::exception_ptr BuildError(RpcStatus status) {
    if (status == RpcStatus::kCancelled) {
        return std::make_exception_ptr(te::coro::OperationCancelled{});
    }
    return std::make_exception_ptr(RpcError(status));
}

constexpr std::size_t kRpcStatusCount =
    static_cast<std::size_t>(RpcStatus::kProtocolError) + 1;
static_assert(
    kRpcStatusCount ==
        static_cast<std::size_t>(RpcStatus::kProtocolError) + 1,
    "ErrorForStatus must cover every RpcStatus");

const std::exception_ptr& ErrorForStatus(RpcStatus status) noexcept {
    try {
        static const std::array<std::exception_ptr, kRpcStatusCount>
            errors = []() {
            std::array<std::exception_ptr, kRpcStatusCount> result;
            for (std::size_t index = 0;
                 index < result.size();
                 ++index) {
                result[index] =
                    BuildError(static_cast<RpcStatus>(index));
            }
            return result;
        }();

        const auto index = static_cast<std::size_t>(status);
        if (index < errors.size()) {
            return errors[index];
        }
        return errors[static_cast<std::size_t>(
            RpcStatus::kInternalError)];
    } catch (...) {
        std::terminate();
    }
}

bool IsInInitiatorLoop(
    const std::weak_ptr<LoopAlive>& weak_alive) noexcept {
    try {
        const auto alive = weak_alive.lock();
        if (!alive) {
            return false;
        }
        const std::lock_guard lock(alive->mu);
        return alive->alive &&
               alive->loop != nullptr &&
               alive->loop->IsInLoopThread();
    } catch (...) {
        return false;
    }
}

bool CancelTimerWithAlive(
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

void CancelTimerFor(const std::shared_ptr<CallState>& call) noexcept {
    std::optional<te::net::TimerId> timer_id;
    {
        const std::lock_guard lock(call->timer_mu);
        timer_id = call->timer_id;
        call->timer_id.reset();
        (void)call->timer_handled->exchange(
            true, std::memory_order_acq_rel);
    }
    if (timer_id) {
        (void)CancelTimerWithAlive(call->loop_alive, *timer_id);
    }
}

void DeliverStoredOutcome(
    const std::shared_ptr<CallState>& call) noexcept {
    if (call->outcome_response) {
        call->cb.SetValue(std::move(*call->outcome_response));
    } else if (call->outcome_error) {
        call->cb.SetException(call->outcome_error);
    } else {
        call->cb.SetException(
            ErrorForStatus(RpcStatus::kLoopStopped));
    }
}

void DeliverPostedOutcome(
    const std::shared_ptr<CallState>& call) noexcept {
    if (IsInInitiatorLoop(call->loop_alive)) {
        DeliverStoredOutcome(call);
        return;
    }

    std::function<void()> task;
    std::function<void()> on_drop;
    try {
        task = [call]() {
            DeliverStoredOutcome(call);
        };
        on_drop = [call]() {
            auto callback = call->cb;
            callback.SetException(
                ErrorForStatus(RpcStatus::kLoopStopped));
        };
    } catch (...) {
        call->cb.SetException(
            ErrorForStatus(RpcStatus::kLoopStopped));
        return;
    }

    const bool posted = EventLoopExecutor::TryPost(
        call->loop_alive, std::move(task), std::move(on_drop));
    if (!posted) {
        call->cb.SetException(
            ErrorForStatus(RpcStatus::kLoopStopped));
    }
}

bool CompleteClaimed(
    const std::shared_ptr<CallState>& call,
    RpcResponse response) noexcept {
    if (call->completed.exchange(true, std::memory_order_acq_rel)) {
        return false;
    }
    call->outcome_response.emplace(std::move(response));
    CancelTimerFor(call);
    DeliverPostedOutcome(call);
    return true;
}

bool CompleteClaimed(
    const std::shared_ptr<CallState>& call,
    RpcStatus status) noexcept {
    if (call->completed.exchange(true, std::memory_order_acq_rel)) {
        return false;
    }
    call->outcome_error = ErrorForStatus(status);
    CancelTimerFor(call);
    DeliverPostedOutcome(call);
    return true;
}

bool TableCompleteError(
    const std::shared_ptr<detail::TableState>& table,
    std::uint64_t req_id,
    RpcStatus status) noexcept {
    std::shared_ptr<CallState> call;
    {
        const std::lock_guard lock(table->mu);
        const auto it = table->pending.find(req_id);
        if (it == table->pending.end()) {
            return false;
        }
        call = std::move(it->second);
        table->pending.erase(it);
    }
    return CompleteClaimed(call, status);
}

bool TableCompleteCall(
    const std::shared_ptr<detail::TableState>& table,
    const std::shared_ptr<CallState>& call,
    RpcStatus status) noexcept {
    bool is_current = false;
    try {
        const std::lock_guard lock(table->mu);
        const auto it = table->pending.find(call->req_id);
        is_current =
            it != table->pending.end() &&
            it->second == call;
        if (is_current) {
            table->pending.erase(it);
        }
    } catch (...) {
        return false;
    }
    return is_current && CompleteClaimed(call, status);
}

std::size_t TableFailAll(
    const std::shared_ptr<detail::TableState>& table,
    RpcStatus status,
    bool close_table) noexcept {
    std::unordered_map<std::uint64_t, std::shared_ptr<CallState>> pending;
    {
        const std::lock_guard lock(table->mu);
        if (close_table) {
            table->closed = true;
        }
        pending.swap(table->pending);
    }

    std::size_t completed = 0;
    for (auto& entry : pending) {
        if (CompleteClaimed(entry.second, status)) {
            ++completed;
        }
    }
    return completed;
}

std::shared_ptr<CallState> AddCall(
    const std::shared_ptr<detail::TableState>& table,
    std::uint64_t req_id,
    te::coro::Callback<RpcResponse> callback) {
    std::shared_ptr<CallState> call;
    {
        const std::lock_guard lock(table->mu);
        if (table->closed ||
            table->pending.find(req_id) != table->pending.end()) {
            return nullptr;
        }
        call = std::make_shared<CallState>(
            table->loop_alive, std::move(callback), req_id);
        table->pending.emplace(req_id, call);
    }
    return call;
}

bool TableCompleteDrop(
    const std::shared_ptr<detail::TableState>& table,
    const std::shared_ptr<CallState>& call) noexcept {
    {
        const std::lock_guard lock(table->mu);
        const auto it = table->pending.find(call->req_id);
        if (it == table->pending.end() ||
            it->second != call) {
            return false;
        }
        table->pending.erase(it);
    }

    if (call->completed.exchange(true, std::memory_order_acq_rel)) {
        return false;
    }
    call->outcome_error =
        ErrorForStatus(RpcStatus::kLoopStopped);
    {
        const std::lock_guard lock(call->timer_mu);
        call->timer_id.reset();
        (void)call->timer_handled->exchange(
            true, std::memory_order_acq_rel);
    }
    // Timer teardown can race loop unwinding, so preserve posted delivery.
    DeliverPostedOutcome(call);
    return true;
}

void DetachedTimerComplete(
    const std::weak_ptr<CallState>& weak_call,
    RpcStatus status) noexcept {
    const auto call = weak_call.lock();
    if (!call ||
        call->completed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    call->outcome_error = ErrorForStatus(status);
    {
        const std::lock_guard lock(call->timer_mu);
        call->timer_id.reset();
        (void)call->timer_handled->exchange(
            true, std::memory_order_acq_rel);
    }
    DeliverPostedOutcome(call);
}

class TimerGuard final {
public:
    TimerGuard(
        std::weak_ptr<CallState> weak_call,
        std::weak_ptr<detail::TableState> weak_table,
        std::shared_ptr<std::atomic<bool>> handled)
        : weak_call_(std::move(weak_call)),
          weak_table_(std::move(weak_table)),
          handled_(std::move(handled)) {}

    TimerGuard(const TimerGuard&) = delete;
    TimerGuard& operator=(const TimerGuard&) = delete;

    ~TimerGuard() noexcept {
        if (handled_->exchange(true, std::memory_order_acq_rel)) {
            return;
        }
        const auto call = weak_call_.lock();
        if (!call) {
            return;
        }
        const auto table = weak_table_.lock();
        if (table) {
            (void)TableCompleteDrop(table, call);
            return;
        }
        DetachedTimerComplete(
            weak_call_, RpcStatus::kLoopStopped);
    }

    void Fire() noexcept {
        if (handled_->exchange(true, std::memory_order_acq_rel)) {
            return;
        }
        const auto call = weak_call_.lock();
        if (!call) {
            return;
        }
        const auto table = weak_table_.lock();
        if (table) {
            (void)TableCompleteCall(
                table, call, RpcStatus::kTimeout);
            return;
        }
        DetachedTimerComplete(
            weak_call_, RpcStatus::kTimeout);
    }

private:
    std::weak_ptr<CallState> weak_call_;
    std::weak_ptr<detail::TableState> weak_table_;
    std::shared_ptr<std::atomic<bool>> handled_;
};

std::optional<te::net::TimerId> ScheduleTimeout(
    const std::weak_ptr<LoopAlive>& weak_alive,
    const std::shared_ptr<CallState>& call,
    const std::weak_ptr<detail::TableState>& weak_table,
    std::chrono::milliseconds timeout) noexcept {
    std::shared_ptr<TimerGuard> guard;
    try {
        std::shared_ptr<std::atomic<bool>> handled;
        {
            const std::lock_guard lock(call->timer_mu);
            handled = call->timer_handled;
        }
        guard = std::make_shared<TimerGuard>(
            call, weak_table, std::move(handled));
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
        const auto timer_id = alive->loop->RunAfter(
            static_cast<double>(timeout.count()) / 1000.0,
            [guard]() mutable { guard->Fire(); });
        if (!timer_id.Valid()) {
            return std::nullopt;
        }
        return timer_id;
    } catch (...) {
        return std::nullopt;
    }
}

void StoreTimerId(
    const std::shared_ptr<CallState>& call,
    te::net::TimerId timer_id) noexcept {
    {
        const std::lock_guard lock(call->timer_mu);
        if (!call->completed.load(std::memory_order_acquire)) {
            call->timer_id = timer_id;
            return;
        }
        call->timer_id.reset();
        (void)call->timer_handled->exchange(
            true, std::memory_order_acq_rel);
    }
    (void)CancelTimerWithAlive(call->loop_alive, timer_id);
}

std::shared_ptr<CallState> RegisterCall(
    const std::shared_ptr<detail::TableState>& table,
    std::uint64_t req_id,
    te::coro::Callback<RpcResponse> callback,
    std::chrono::milliseconds timeout) {
    auto call = AddCall(
        table, req_id, std::move(callback));
    if (!call || timeout <= std::chrono::milliseconds::zero()) {
        return call;
    }

    const auto timer_id = ScheduleTimeout(
        table->loop_alive,
        call,
        table,
        timeout);
    if (!timer_id) {
        (void)TableCompleteCall(
            table, call, RpcStatus::kLoopStopped);
        return call;
    }
    StoreTimerId(call, *timer_id);
    return call;
}

void AbortAfterStartFailure(
    const std::shared_ptr<detail::TableState>& table,
    const std::shared_ptr<CallState>& call) noexcept {
    try {
        const std::lock_guard lock(table->mu);
        const auto it = table->pending.find(call->req_id);
        if (it != table->pending.end() &&
            it->second == call) {
            table->pending.erase(it);
        }
    } catch (...) {
    }

    if (!call->completed.exchange(
            true, std::memory_order_acq_rel)) {
        CancelTimerFor(call);
    }
}

}  // namespace

class PendingCallAwaiter::Impl final {
public:
    struct StopTarget final {
        void Bind(
            const std::shared_ptr<detail::TableState>& table,
            const std::shared_ptr<CallState>& call) noexcept {
            try {
                const std::lock_guard lock(mu);
                weak_table = table;
                weak_call = call;
            } catch (...) {
            }
        }

        [[nodiscard]] bool StopRequested() const noexcept {
            return stop_requested.load(
                std::memory_order_acquire);
        }

        void RequestStop() noexcept {
            stop_requested.store(
                true, std::memory_order_release);
            std::shared_ptr<detail::TableState> table;
            std::shared_ptr<CallState> call;
            try {
                const std::lock_guard lock(mu);
                table = weak_table.lock();
                call = weak_call.lock();
            } catch (...) {
                return;
            }
            if (table && call) {
                (void)TableCompleteCall(
                    table, call, RpcStatus::kCancelled);
            }
        }

        std::atomic<bool> stop_requested{false};
        std::mutex mu;
        std::weak_ptr<detail::TableState> weak_table;
        std::weak_ptr<CallState> weak_call;
    };

    struct Start {
        std::shared_ptr<detail::TableState> table;
        std::uint64_t req_id;
        std::chrono::milliseconds timeout;
        std::function<void()> start_send_fn;
        std::shared_ptr<StopTarget> stop_target;

        void operator()(te::coro::Callback<RpcResponse> callback) const {
            const auto call = RegisterCall(
                table, req_id, std::move(callback), timeout);
            if (!call) {
                throw RpcError(
                    RpcStatus::kInternalError,
                    "pending call registration failed");
            }
            if (call->completed.load(std::memory_order_acquire)) {
                return;
            }
            stop_target->Bind(table, call);
            if (stop_target->StopRequested()) {
                (void)TableCompleteCall(
                    table, call, RpcStatus::kCancelled);
                return;
            }
            if (call->completed.load(std::memory_order_acquire)) {
                return;
            }
            if (!start_send_fn) {
                return;
            }
            try {
                start_send_fn();
            } catch (...) {
                AbortAfterStartFailure(table, call);
                throw;
            }
        }
    };

    using Inner = te::coro::CallbackAwaiter<RpcResponse, Start>;

    struct StopHandler {
        std::shared_ptr<StopTarget> target;

        void operator()() const noexcept {
            target->RequestStop();
        }
    };

    using StopCallback = std::stop_callback<StopHandler>;
    static_assert(
        std::is_nothrow_constructible_v<
            StopCallback,
            const std::stop_token&,
            StopHandler>,
        "std::stop_callback<StopHandler> construction must be noexcept");

    Impl(
        std::shared_ptr<detail::TableState> table,
        std::uint64_t req_id,
        std::chrono::milliseconds timeout,
        std::stop_token stop_token,
        std::function<void()> start_send_fn)
        : stop_token_(std::move(stop_token)),
          stop_target_(std::make_shared<StopTarget>()),
          inner_(Start{
              std::move(table),
              req_id,
              timeout,
              std::move(start_send_fn),
              stop_target_}) {}

    bool Suspend(std::coroutine_handle<> continuation) {
        if (stop_token_.stop_requested()) {
            cancelled_before_start_ = true;
            return false;
        }

        if (stop_token_.stop_possible()) {
            stop_callback_.emplace(
                stop_token_, StopHandler{stop_target_});
            if (stop_token_.stop_requested()) {
                cancelled_before_start_ = true;
                return false;
            }
        }
        return inner_.await_suspend(continuation);
    }

    RpcResponse Resume() {
        stop_callback_.reset();
        if (cancelled_before_start_) {
            throw te::coro::OperationCancelled{};
        }
        return inner_.await_resume();
    }

private:
    std::stop_token stop_token_;
    bool cancelled_before_start_{false};
    std::shared_ptr<StopTarget> stop_target_;
    Inner inner_;
    std::optional<StopCallback> stop_callback_;
};

PendingCallTable::PendingCallTable(
    EventLoopExecutor& executor)
    : state_(std::make_shared<detail::TableState>(
          executor.AliveToken())) {}

PendingCallTable::~PendingCallTable() noexcept {
    try {
        (void)TableFailAll(
            state_, RpcStatus::kLoopStopped, true);
    } catch (...) {
    }
}

std::shared_ptr<CallState> PendingCallTable::Register(
    std::uint64_t req_id,
    te::coro::Callback<RpcResponse> callback,
    std::chrono::milliseconds timeout) {
    return RegisterCall(
        state_, req_id, std::move(callback), timeout);
}

bool PendingCallTable::CompleteResponse(
    std::uint64_t req_id,
    RpcResponse response) {
    std::shared_ptr<CallState> call;
    {
        const std::lock_guard lock(state_->mu);
        const auto it = state_->pending.find(req_id);
        if (it == state_->pending.end()) {
            return false;
        }
        call = std::move(it->second);
        state_->pending.erase(it);
    }
    return CompleteClaimed(call, std::move(response));
}

bool PendingCallTable::CompleteError(
    std::uint64_t req_id,
    RpcStatus status) {
    return TableCompleteError(state_, req_id, status);
}

bool PendingCallTable::Cancel(std::uint64_t req_id) {
    return CompleteError(req_id, RpcStatus::kCancelled);
}

std::size_t PendingCallTable::FailAll(RpcStatus status) {
    return TableFailAll(state_, status, false);
}

std::size_t PendingCallTable::Size() const noexcept {
    const std::lock_guard lock(state_->mu);
    return state_->pending.size();
}

PendingCallAwaiter::PendingCallAwaiter(
    PendingCallTable& table,
    std::uint64_t req_id,
    std::chrono::milliseconds timeout,
    std::stop_token stop_token,
    std::function<void()> start_send_fn)
    : impl_(std::make_unique<Impl>(
          table.state_,
          req_id,
          timeout,
          std::move(stop_token),
          std::move(start_send_fn))) {}

PendingCallAwaiter::~PendingCallAwaiter() = default;

PendingCallAwaiter::PendingCallAwaiter(
    PendingCallAwaiter&&) noexcept = default;

PendingCallAwaiter& PendingCallAwaiter::operator=(
    PendingCallAwaiter&&) noexcept = default;

bool PendingCallAwaiter::await_ready() const noexcept {
    return false;
}

bool PendingCallAwaiter::await_suspend(
    std::coroutine_handle<> continuation) {
    return impl_->Suspend(continuation);
}

RpcResponse PendingCallAwaiter::await_resume() {
    return impl_->Resume();
}

PendingCallAwaiter AwaitCall(
    PendingCallTable& table,
    std::uint64_t req_id,
    std::chrono::milliseconds timeout,
    std::stop_token stop_token,
    std::function<void()> start_send_fn) {
    return PendingCallAwaiter{
        table,
        req_id,
        timeout,
        std::move(stop_token),
        std::move(start_send_fn)};
}

}  // namespace te::rpc
