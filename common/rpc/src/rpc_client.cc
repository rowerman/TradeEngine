#include "te/rpc/rpc_client.h"

#include "te/coro/callback_awaiter.h"
#include "te/net/buffer.h"
#include "te/net/event_loop.h"
#include "te/net/tcp_client.h"
#include "te/net/tcp_connection.h"
#include "te/rpc/event_loop_executor.h"

#include <algorithm>
#include <chrono>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <utility>
#include <vector>

namespace te::rpc {
namespace {

using SteadyClock = std::chrono::steady_clock;

class ConnectionWaiter final {
public:
    ConnectionWaiter(std::weak_ptr<LoopAlive> alive)
        : alive_(std::move(alive)) {}

    [[nodiscard]] bool Completed() const noexcept {
        const std::lock_guard lock(mu_);
        return completed_;
    }

    void Attach(te::coro::Callback<RpcStatus> callback) noexcept {
        te::coro::Callback<RpcStatus> deliver;
        RpcStatus status = RpcStatus::kOk;
        bool should_deliver = false;
        {
            const std::lock_guard lock(mu_);
            if (!callback_attached_) {
                callback_attached_ = true;
                callback_ = std::move(callback);
            }
            if (completed_ && !delivered_) {
                delivered_ = true;
                should_deliver = true;
                deliver = callback_;
                status = status_;
            }
        }
        if (should_deliver) {
            Deliver(std::move(deliver), status);
        }
    }

    void SetTimer(te::net::TimerId timer_id) noexcept {
        std::optional<te::net::TimerId> cancel;
        {
            const std::lock_guard lock(mu_);
            if (completed_) {
                cancel = timer_id;
            } else {
                timer_id_ = timer_id;
            }
        }
        if (cancel) {
            Cancel(*cancel);
        }
    }

    void Complete(RpcStatus status) noexcept {
        te::coro::Callback<RpcStatus> deliver;
        std::optional<te::net::TimerId> timer_id;
        bool should_deliver = false;
        {
            const std::lock_guard lock(mu_);
            if (completed_) {
                return;
            }
            completed_ = true;
            status_ = status;
            if (callback_attached_) {
                delivered_ = true;
                should_deliver = true;
                deliver = callback_;
            }
            if (timer_id_) {
                timer_id = timer_id_;
                timer_id_.reset();
            }
        }
        if (timer_id) {
            Cancel(*timer_id);
        }
        if (should_deliver) {
            Deliver(std::move(deliver), status);
        }
    }

private:
    void Deliver(
        te::coro::Callback<RpcStatus> callback,
        RpcStatus status) const noexcept {
        (void)EventLoopExecutor::TryPost(
            alive_,
            [callback, status]() mutable { callback(status); },
            [callback]() mutable {
                callback(RpcStatus::kLoopStopped);
            });
    }

    void Cancel(te::net::TimerId timer_id) const noexcept {
        try {
            const auto alive = alive_.lock();
            if (!alive) {
                return;
            }
            const std::lock_guard lock(alive->mu);
            if (alive->alive && alive->loop != nullptr) {
                alive->loop->Cancel(timer_id);
            }
        } catch (...) {
        }
    }

    std::weak_ptr<LoopAlive> alive_;
    mutable std::mutex mu_;
    te::coro::Callback<RpcStatus> callback_;
    std::optional<te::net::TimerId> timer_id_;
    RpcStatus status_{RpcStatus::kOk};
    bool callback_attached_{false};
    bool completed_{false};
    bool delivered_{false};
};

struct CancelWaiterHandler {
    std::weak_ptr<ConnectionWaiter> waiter;

    void operator()() const noexcept {
        if (const auto active = waiter.lock()) {
            active->Complete(RpcStatus::kCancelled);
        }
    }
};

}  // namespace

class RpcClient::Impl final
    : public std::enable_shared_from_this<RpcClient::Impl> {
public:
    Impl(
        te::net::EventLoop* loop,
        const te::net::InetAddress& server_addr,
        RpcClientOptions options)
        : options_(std::move(options)),
          executor_(loop),
          tcp_client_(std::make_unique<te::net::TcpClient>(
              loop,
              server_addr,
              options_.name)) {}

    ~Impl() {
        Stop();
    }

    void Start() {
        if (options_.enable_retry) {
            tcp_client_->EnableRetry();
        }

        const std::weak_ptr<Impl> weak_impl = weak_from_this();
        tcp_client_->SetConnectionCallback(
            [weak_impl](const te::net::TcpConnectionPtr& conn) mutable {
                if (const auto self = weak_impl.lock()) {
                    self->OnConnection(conn);
                }
            });
        tcp_client_->SetMessageCallback(
            [weak_impl](
                const te::net::TcpConnectionPtr& conn,
                te::net::Buffer* buffer,
                te::net::Timestamp) mutable {
                if (const auto self = weak_impl.lock()) {
                    self->OnMessage(conn, buffer);
                }
            });
    }

    void Connect() noexcept {
        const std::lock_guard control_lock(control_mu_);
        bool launch = false;
        try {
            {
                const std::lock_guard lock(state_mu_);
                if (stopped_ || connect_requested_) {
                    return;
                }
                connect_requested_ = true;
                launch = true;
            }
            if (launch) {
                tcp_client_->Connect();
            }
        } catch (...) {
            const std::lock_guard lock(state_mu_);
            connect_requested_ = false;
        }
    }

    void Stop() noexcept {
        std::shared_ptr<RpcChannel> channel;
        te::net::TcpConnectionPtr connection;
        std::vector<std::shared_ptr<ConnectionWaiter>> waiters;
        std::optional<te::net::TimerId> heartbeat_timer;
        try {
            {
                const std::lock_guard control_lock(control_mu_);
                {
                    const std::lock_guard lock(state_mu_);
                    if (stopped_) {
                        return;
                    }
                    stopped_ = true;
                    connect_requested_ = false;
                    ++connection_generation_;
                    channel = std::move(active_channel_);
                    connection = std::move(active_connection_);
                    heartbeat_timer = std::move(heartbeat_timer_);
                    waiters = TakeWaitersLocked();
                }
                try {
                    tcp_client_->Stop();
                } catch (...) {
                }
                try {
                    tcp_client_->Disconnect();
                } catch (...) {
                }
                try {
                    if (connection) {
                        connection->ForceClose();
                    }
                } catch (...) {
                }
            }

            if (heartbeat_timer) {
                (void)executor_.CancelTimer(*heartbeat_timer);
            }
            for (const auto& waiter : waiters) {
                waiter->Complete(RpcStatus::kLoopStopped);
            }
            if (channel && connection) {
                channel->OnClose(connection);
            }
            executor_.Invalidate();
        } catch (...) {
        }
    }

    [[nodiscard]] CallOptions DefaultCallOptions() const {
        return options_.default_call_options;
    }

    [[nodiscard]] std::shared_ptr<RpcChannel>
    ActiveChannel() const noexcept {
        const std::lock_guard lock(state_mu_);
        return active_channel_;
    }

    [[nodiscard]] bool IsStopped() const noexcept {
        const std::lock_guard lock(state_mu_);
        return stopped_;
    }

    void RegisterConnectionWaiter(
        const std::shared_ptr<ConnectionWaiter>& waiter,
        std::chrono::milliseconds timeout) noexcept {
        std::optional<RpcStatus> immediate_status;
        try {
            if (waiter->Completed()) {
                return;
            }

            bool launch = false;
            bool connect_failed = false;
            {
                const std::lock_guard control_lock(control_mu_);
                {
                    const std::lock_guard lock(state_mu_);
                    if (stopped_) {
                        immediate_status = RpcStatus::kLoopStopped;
                    } else if (active_channel_) {
                        immediate_status = RpcStatus::kOk;
                    } else {
                        waiters_.erase(
                            std::remove_if(
                                waiters_.begin(),
                                waiters_.end(),
                                [](const auto& weak_waiter) {
                                    return weak_waiter.expired();
                                }),
                            waiters_.end());
                        waiters_.push_back(waiter);
                        if (!connect_requested_) {
                            connect_requested_ = true;
                            launch = true;
                        }
                    }
                }
                if (launch) {
                    try {
                        tcp_client_->Connect();
                    } catch (...) {
                        {
                            const std::lock_guard lock(state_mu_);
                            connect_requested_ = false;
                        }
                        connect_failed = true;
                    }
                }
            }

            if (immediate_status) {
                waiter->Complete(*immediate_status);
                return;
            }
            if (connect_failed) {
                waiter->Complete(RpcStatus::kConnectionClosed);
                return;
            }

            const double delay_seconds =
                static_cast<double>(timeout.count()) / 1000.0;
            const auto timer_id = executor_.RunAfter(
                delay_seconds,
                [weak_waiter = std::weak_ptr<ConnectionWaiter>(waiter)]() {
                    if (const auto active = weak_waiter.lock()) {
                        active->Complete(RpcStatus::kTimeout);
                    }
                });
            if (!timer_id) {
                waiter->Complete(RpcStatus::kLoopStopped);
                return;
            }
            waiter->SetTimer(*timer_id);
        } catch (...) {
            waiter->Complete(RpcStatus::kInternalError);
        }
    }

    [[nodiscard]] static te::coro::Task<RpcStatus>
    AwaitConnection(
        const std::shared_ptr<Impl>& impl,
        std::chrono::milliseconds timeout,
        std::stop_token stop_token) {
        auto waiter =
            std::make_shared<ConnectionWaiter>(impl->executor_.AliveToken());
        using StopCallback =
            std::stop_callback<CancelWaiterHandler>;
        std::optional<StopCallback> stop_callback;
        if (stop_token.stop_possible()) {
            stop_callback.emplace(
                stop_token,
                CancelWaiterHandler{waiter});
        }

        const RpcStatus status =
            co_await te::coro::FromCallback<RpcStatus>(
                [impl, waiter, timeout](
                    te::coro::Callback<RpcStatus> callback) {
                    waiter->Attach(std::move(callback));
                    impl->RegisterConnectionWaiter(waiter, timeout);
                });
        co_return status;
    }

    [[nodiscard]] static te::coro::Task<RpcResult> CallImpl(
        std::shared_ptr<Impl> impl,
        std::uint32_t method_id,
        std::string payload,
        CallOptions options) {
        if (impl->IsStopped() || options.stop_token.stop_requested()) {
            const RpcStatus status =
                impl->IsStopped()
                ? RpcStatus::kLoopStopped
                : RpcStatus::kCancelled;
            co_return RpcResult{status, {}};
        }

        if (options.timeout <= std::chrono::milliseconds::zero()) {
            co_return RpcResult{RpcStatus::kTimeout, {}};
        }

        const auto started_at = SteadyClock::now();
        const auto max_timeout =
            std::chrono::duration_cast<std::chrono::milliseconds>(
                SteadyClock::time_point::max() - started_at);
        const auto deadline =
            options.timeout >= max_timeout
            ? SteadyClock::time_point::max()
            : started_at + options.timeout;
        bool connection_reported_ready = false;

        for (;;) {
            if (options.stop_token.stop_requested()) {
                co_return RpcResult{RpcStatus::kCancelled, {}};
            }

            const auto channel = impl->ActiveChannel();
            if (channel) {
                const auto now = SteadyClock::now();
                if (now >= deadline) {
                    co_return RpcResult{RpcStatus::kTimeout, {}};
                }
                const auto remaining =
                    std::chrono::ceil<std::chrono::milliseconds>(
                        deadline - now);
                options.timeout = remaining;
                co_return co_await channel->Call(
                    method_id,
                    std::move(payload),
                    std::move(options));
            }
            if (connection_reported_ready &&
                !impl->options_.enable_retry) {
                co_return RpcResult{
                    RpcStatus::kConnectionClosed,
                    {}};
            }

            const auto now = SteadyClock::now();
            if (now >= deadline) {
                co_return RpcResult{RpcStatus::kTimeout, {}};
            }
            const auto remaining =
                std::chrono::ceil<std::chrono::milliseconds>(
                    deadline - now);
            const RpcStatus status = co_await AwaitConnection(
                impl,
                remaining,
                options.stop_token);
            if (status != RpcStatus::kOk) {
                co_return RpcResult{status, {}};
            }
            connection_reported_ready = true;
        }
    }

private:
    [[nodiscard]] std::vector<std::shared_ptr<ConnectionWaiter>>
    TakeWaitersLocked() {
        std::vector<std::shared_ptr<ConnectionWaiter>> active;
        for (const auto& weak_waiter : waiters_) {
            if (const auto waiter = weak_waiter.lock()) {
                active.push_back(waiter);
            }
        }
        waiters_.clear();
        return active;
    }

    void OnConnection(const te::net::TcpConnectionPtr& connection) noexcept {
        try {
            if (connection->Connected()) {
                HandleConnected(connection);
            } else if (connection->Disconnected()) {
                HandleDisconnected(connection);
            }
        } catch (...) {
        }
    }

    void HandleConnected(
        const te::net::TcpConnectionPtr& connection) noexcept {
        std::shared_ptr<RpcChannel> channel;
        try {
            channel = RpcChannel::Create(
                connection,
                executor_,
                options_.max_frame_size);
        } catch (...) {
            connection->ForceClose();
            return;
        }

        std::vector<std::shared_ptr<ConnectionWaiter>> waiters;
        std::optional<te::net::TimerId> replaced_timer;
        std::shared_ptr<RpcChannel> replaced_channel;
        te::net::TcpConnectionPtr replaced_connection;
        bool reject = false;
        {
            const std::lock_guard lock(state_mu_);
            if (stopped_) {
                reject = true;
            } else {
                ++connection_generation_;
                replaced_channel = std::move(active_channel_);
                replaced_connection = std::move(active_connection_);
                active_channel_ = channel;
                active_connection_ = connection;
                waiters = TakeWaitersLocked();
                replaced_timer = std::move(heartbeat_timer_);
                ScheduleHeartbeatLocked(connection_generation_);
            }
        }

        if (replaced_timer) {
            (void)executor_.CancelTimer(*replaced_timer);
        }
        if (replaced_channel && replaced_connection) {
            replaced_channel->OnClose(replaced_connection);
        }
        if (reject) {
            channel->OnClose(connection);
            connection->ForceClose();
            return;
        }
        for (const auto& waiter : waiters) {
            waiter->Complete(RpcStatus::kOk);
        }
    }

    void HandleDisconnected(
        const te::net::TcpConnectionPtr& connection) noexcept {
        std::shared_ptr<RpcChannel> channel;
        std::vector<std::shared_ptr<ConnectionWaiter>> waiters;
        std::optional<te::net::TimerId> heartbeat_timer;
        {
            const std::lock_guard lock(state_mu_);
            if (active_connection_.get() != connection.get()) {
                return;
            }
            channel = std::move(active_channel_);
            active_connection_.reset();
            ++connection_generation_;
            heartbeat_timer = std::move(heartbeat_timer_);
            if (!options_.enable_retry) {
                connect_requested_ = false;
            }
            waiters = TakeWaitersLocked();
        }

        if (heartbeat_timer) {
            (void)executor_.CancelTimer(*heartbeat_timer);
        }
        if (channel) {
            channel->OnClose(connection);
        }
        for (const auto& waiter : waiters) {
            waiter->Complete(RpcStatus::kConnectionClosed);
        }
    }

    void OnMessage(
        const te::net::TcpConnectionPtr& connection,
        te::net::Buffer* buffer) noexcept {
        try {
            std::shared_ptr<RpcChannel> channel;
            {
                const std::lock_guard lock(state_mu_);
                if (active_connection_.get() == connection.get()) {
                    channel = active_channel_;
                }
            }
            if (channel) {
                channel->OnMessage(connection, buffer);
            }
        } catch (...) {
        }
    }

    void ScheduleHeartbeatLocked(std::uint64_t generation) noexcept {
        if (stopped_ ||
            generation != connection_generation_ ||
            options_.heartbeat_interval <=
                std::chrono::milliseconds::zero()) {
            return;
        }

        const double delay_seconds =
            static_cast<double>(options_.heartbeat_interval.count()) /
            1000.0;
        heartbeat_timer_ = executor_.RunAfter(
            delay_seconds,
            [weak_impl = weak_from_this(), generation]() {
                if (const auto self = weak_impl.lock()) {
                    self->SendHeartbeat(generation);
                }
            });
    }

    void SendHeartbeat(std::uint64_t generation) noexcept {
        std::shared_ptr<RpcChannel> channel;
        {
            const std::lock_guard lock(state_mu_);
            if (stopped_ ||
                generation != connection_generation_ ||
                !active_channel_) {
                return;
            }
            channel = active_channel_;
        }

        (void)channel->SendHeartbeat();

        {
            const std::lock_guard lock(state_mu_);
            if (!stopped_ &&
                generation == connection_generation_ &&
                active_channel_ == channel) {
                ScheduleHeartbeatLocked(generation);
            }
        }
    }

    const RpcClientOptions options_;
    EventLoopExecutor executor_;
    std::unique_ptr<te::net::TcpClient> tcp_client_;

    std::mutex control_mu_;
    mutable std::mutex state_mu_;
    std::shared_ptr<RpcChannel> active_channel_;
    te::net::TcpConnectionPtr active_connection_;
    std::optional<te::net::TimerId> heartbeat_timer_;
    std::vector<std::weak_ptr<ConnectionWaiter>> waiters_;
    std::uint64_t connection_generation_{0};
    bool connect_requested_{false};
    bool stopped_{false};
};

RpcClient::RpcClient(
    te::net::EventLoop* loop,
    const te::net::InetAddress& server_addr,
    RpcClientOptions options)
    : impl_(std::make_shared<Impl>(
          loop,
          server_addr,
          std::move(options))) {
    impl_->Start();
}

RpcClient::~RpcClient() {
    impl_->Stop();
}

void RpcClient::Connect() noexcept {
    impl_->Connect();
}

void RpcClient::Stop() noexcept {
    impl_->Stop();
}

te::coro::Task<RpcResult> RpcClient::Call(
    std::uint32_t method_id,
    std::string payload) {
    return Impl::CallImpl(
        impl_,
        method_id,
        std::move(payload),
        impl_->DefaultCallOptions());
}

te::coro::Task<RpcResult> RpcClient::Call(
    std::uint32_t method_id,
    std::string payload,
    CallOptions options) {
    return Impl::CallImpl(
        impl_,
        method_id,
        std::move(payload),
        std::move(options));
}

}  // namespace te::rpc
