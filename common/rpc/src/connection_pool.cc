#include "te/rpc/connection_pool.h"

#include "te/coro/task.h"
#include "te/net/event_loop.h"
#include "te/rpc/event_loop_executor.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace te::rpc {
namespace {

class DetachedTask {
public:
    struct promise_type {
        DetachedTask get_return_object() noexcept {
            return DetachedTask{
                std::coroutine_handle<promise_type>::from_promise(*this)};
        }

        std::suspend_always initial_suspend() const noexcept {
            return {};
        }

        std::suspend_never final_suspend() const noexcept {
            return {};
        }

        void return_void() const noexcept {}

        [[noreturn]] void unhandled_exception() const noexcept {
            std::terminate();
        }
    };

    using handle_type = std::coroutine_handle<promise_type>;

    DetachedTask() noexcept = default;
    explicit DetachedTask(handle_type handle) noexcept : handle_(handle) {}

    DetachedTask(const DetachedTask&) = delete;
    DetachedTask& operator=(const DetachedTask&) = delete;

    DetachedTask(DetachedTask&& other) noexcept
        : handle_(std::exchange(other.handle_, {})) {}

    DetachedTask& operator=(DetachedTask&& other) noexcept {
        if (this != &other) {
            if (handle_) {
                handle_.destroy();
            }
            handle_ = std::exchange(other.handle_, {});
        }
        return *this;
    }

    ~DetachedTask() {
        if (handle_) {
            handle_.destroy();
        }
    }

    void Start() noexcept {
        const auto handle = std::exchange(handle_, {});
        handle.resume();
    }

private:
    handle_type handle_{};
};

}  // namespace

class ConnectionPool::Impl final
    : public std::enable_shared_from_this<ConnectionPool::Impl> {
public:
    class ProbeGuard final {
    public:
        ProbeGuard(
            std::shared_ptr<Impl> self,
            std::unique_lock<std::mutex>&)
            : self_(std::move(self)) {
            ++self_->active_probes_;
        }

        ProbeGuard(ProbeGuard&& other) noexcept
            : self_(std::move(other.self_)) {}

        ProbeGuard& operator=(ProbeGuard&&) = delete;
        ProbeGuard(const ProbeGuard&) = delete;
        ProbeGuard& operator=(const ProbeGuard&) = delete;

        ~ProbeGuard() noexcept {
            if (!self_) {
                return;
            }
            {
                const std::lock_guard stop_lock(self_->stop_mutex_);
                --self_->active_probes_;
            }
            self_->probe_cv_.notify_all();
        }

        [[nodiscard]] Impl* operator->() const noexcept {
            return self_.get();
        }

    private:
        std::shared_ptr<Impl> self_;
    };

    Impl(
        te::net::EventLoop* loop,
        std::vector<te::net::InetAddress> endpoints,
        ConnectionPoolOptions options)
        : loop_(loop),
          executor_(loop),
          options_(std::move(options)),
          clients_(BuildClients(loop, endpoints, options_)),
          addresses_(std::move(endpoints)),
          states_(clients_.size()),
          owner_thread_id_(std::this_thread::get_id()) {
        if (loop == nullptr) {
            throw std::invalid_argument(
                "ConnectionPool requires a non-null EventLoop");
        }
        if (options_.unhealthy_threshold == 0 ||
            options_.healthy_threshold == 0) {
            throw std::invalid_argument(
                "ConnectionPool health thresholds must be positive");
        }
    }

    void StartHealthCheck() {
        if (options_.health_check_method_id &&
            options_.health_check_interval >
                std::chrono::milliseconds::zero()) {
            const double interval_seconds =
                static_cast<double>(
                    options_.health_check_interval.count()) /
                1000.0;
            health_timer_ = loop_->RunEvery(
                interval_seconds,
                [weak_self = weak_from_this()]() {
                    if (const auto self = weak_self.lock()) {
                        self->RunHealthCheck();
                    }
                });
        }
    }

    ~Impl() {
        Stop();
    }

    void Stop() noexcept {
        const bool is_owner =
            std::this_thread::get_id() == owner_thread_id_;
        bool initiate_stop = false;
        {
            std::unique_lock stop_lock(stop_mutex_);
            if (!stop_started_) {
                stop_started_ = true;
                stopped_.store(true, std::memory_order_release);
                initiate_stop = true;
            } else if (is_owner) {
                return;
            } else {
                stop_cv_.wait(
                    stop_lock,
                    [this]() { return stop_complete_; });
            }
        }

        if (!initiate_stop) {
            if (!is_owner) {
                std::unique_lock stop_lock(stop_mutex_);
                (void)probe_cv_.wait_for(
                    stop_lock,
                    std::chrono::seconds{1},
                    [this]() { return active_probes_ == 0; });
            }
            return;
        }

        probe_stop_source_.request_stop();
        if (health_timer_) {
            (void)executor_.CancelTimer(*health_timer_);
        }
        for (auto& state : states_) {
            state.health_probe_in_progress.store(
                false,
                std::memory_order_release);
        }
        for (const auto& client : clients_) {
            client->Stop();
        }
        if (!is_owner) {
            std::unique_lock stop_lock(stop_mutex_);
            (void)probe_cv_.wait_for(
                stop_lock,
                std::chrono::seconds{1},
                [this]() { return active_probes_ == 0; });
        }
        executor_.Invalidate();

        {
            const std::lock_guard stop_lock(stop_mutex_);
            stop_complete_ = true;
        }
        stop_cv_.notify_all();
    }

    [[nodiscard]] std::shared_ptr<RpcClient> SelectClient() {
        RequireOwnerThread();
        const auto index = SelectEndpointOnOwnerThread();
        return index ? clients_[*index] : nullptr;
    }

    [[nodiscard]] std::size_t HealthyCount() const {
        RequireOwnerThread();
        if (stopped_.load(std::memory_order_acquire)) {
            return 0;
        }
        return static_cast<std::size_t>(std::count_if(
            states_.begin(),
            states_.end(),
            [](const EndpointState& state) { return state.healthy; }));
    }

    [[nodiscard]] bool IsHealthy(std::size_t index) const {
        RequireOwnerThread();
        return !stopped_.load(std::memory_order_acquire) &&
               index < states_.size() && states_[index].healthy;
    }

    [[nodiscard]] std::vector<ConnectionPoolEndpointSnapshot>
    EndpointSnapshots() const {
        RequireOwnerThread();
        std::vector<ConnectionPoolEndpointSnapshot> snapshots;
        snapshots.reserve(states_.size());
        const bool stopped =
            stopped_.load(std::memory_order_acquire);
        for (std::size_t index = 0; index < states_.size(); ++index) {
            const auto& state = states_[index];
            snapshots.push_back(ConnectionPoolEndpointSnapshot{
                addresses_[index],
                !stopped && state.healthy,
                state.consecutive_failures,
                state.consecutive_successes,
                state.health_probe_in_progress});
        }
        return snapshots;
    }

    void MarkHealthy(std::size_t index) {
        RequireOwnerThread();
        RequireEndpoint(index);
        auto& state = states_[index];
        state.healthy = true;
        state.consecutive_failures = 0;
        state.consecutive_successes = options_.healthy_threshold;
    }

    void MarkUnhealthy(std::size_t index) {
        RequireOwnerThread();
        RequireEndpoint(index);
        auto& state = states_[index];
        state.healthy = false;
        state.consecutive_failures = options_.unhealthy_threshold;
        state.consecutive_successes = 0;
    }

    void RecordCallResult(std::size_t index, RpcStatus status) {
        RequireOwnerThread();
        RequireEndpoint(index);
        if (stopped_.load(std::memory_order_acquire)) {
            return;
        }
        if (IsClientSemanticError(status) ||
            status == RpcStatus::kLoopStopped) {
            return;
        }
        if (status == RpcStatus::kOk) {
            RecordSuccess(index);
        } else {
            RecordFailure(index);
        }
    }

    [[nodiscard]] static te::coro::Task<RpcResult> CallImpl(
        std::shared_ptr<Impl> self,
        std::uint32_t method_id,
        std::string payload,
        CallOptions options) {
        self->RequireOwnerThread();
        if (self->stopped_.load(std::memory_order_acquire)) {
            co_return RpcResult{RpcStatus::kConnectionClosed, {}};
        }
        if (options.timeout <= std::chrono::milliseconds::zero()) {
            co_return RpcResult{RpcStatus::kTimeout, {}};
        }

        const auto index = self->SelectEndpointOnOwnerThread();
        if (!index) {
            co_return RpcResult{RpcStatus::kConnectionClosed, {}};
        }

        RpcResult result = co_await self->clients_[*index]->Call(
            method_id,
            std::move(payload),
            std::move(options));
        if (!self->stopped_.load(std::memory_order_acquire) &&
            result.status != RpcStatus::kLoopStopped) {
            self->RecordCallResult(*index, result.status);
        }
        co_return result;
    }

private:
    struct EndpointState {
        bool healthy{true};
        std::atomic<bool> health_probe_in_progress{false};
        std::size_t consecutive_failures{0};
        std::size_t consecutive_successes{0};
    };

    [[nodiscard]] static std::vector<std::shared_ptr<RpcClient>>
    BuildClients(
        te::net::EventLoop* loop,
        const std::vector<te::net::InetAddress>& endpoints,
        const ConnectionPoolOptions& options) {
        if (loop == nullptr) {
            return {};
        }
        std::vector<std::shared_ptr<RpcClient>> clients;
        clients.reserve(endpoints.size());
        for (std::size_t index = 0; index < endpoints.size(); ++index) {
            auto client_options = options.client_options;
            client_options.name += "-" + std::to_string(index);
            client_options.enable_retry = true;
            clients.push_back(std::make_shared<RpcClient>(
                loop,
                endpoints[index],
                std::move(client_options)));
        }
        return clients;
    }

    void RequireOwnerThread() const {
        if (std::this_thread::get_id() != owner_thread_id_) {
            throw std::logic_error(
                "ConnectionPool operation must run on its bound EventLoop");
        }
    }

    void RequireEndpoint(std::size_t index) const {
        if (index >= states_.size()) {
            throw std::out_of_range(
                "ConnectionPool endpoint index is out of range");
        }
    }

    [[nodiscard]] std::optional<std::size_t>
    SelectEndpointOnOwnerThread() noexcept {
        if (stopped_.load(std::memory_order_acquire) ||
            clients_.empty()) {
            return std::nullopt;
        }
        for (std::size_t offset = 0; offset < clients_.size(); ++offset) {
            const std::size_t index =
                (next_index_ + offset) % clients_.size();
            if (states_[index].healthy) {
                next_index_ = (index + 1) % clients_.size();
                return index;
            }
        }
        return std::nullopt;
    }

    void RecordSuccess(std::size_t index) noexcept {
        auto& state = states_[index];
        state.consecutive_failures = 0;
        if (state.healthy) {
            state.consecutive_successes =
                std::min(
                    state.consecutive_successes + 1,
                    options_.healthy_threshold);
            return;
        }
        if (state.consecutive_successes <
            options_.healthy_threshold) {
            ++state.consecutive_successes;
        }
        if (state.consecutive_successes >=
            options_.healthy_threshold) {
            state.healthy = true;
        }
    }

    void RecordFailure(std::size_t index) noexcept {
        auto& state = states_[index];
        state.consecutive_successes = 0;
        if (state.consecutive_failures <
            options_.unhealthy_threshold) {
            ++state.consecutive_failures;
        }
        if (state.consecutive_failures >=
            options_.unhealthy_threshold) {
            state.healthy = false;
        }
    }

    void RunHealthCheck() noexcept {
        if (stopped_.load(std::memory_order_acquire) ||
            !options_.health_check_method_id) {
            return;
        }
        for (std::size_t index = 0; index < clients_.size(); ++index) {
            auto& state = states_[index];
            if (state.health_probe_in_progress.load(
                    std::memory_order_acquire)) {
                continue;
            }
            state.health_probe_in_progress.store(
                true,
                std::memory_order_release);
            if (options_.health_check_timeout <=
                std::chrono::milliseconds::zero()) {
                if (!stopped_.load(std::memory_order_acquire)) {
                    RecordFailure(index);
                }
                state.health_probe_in_progress.store(
                    false,
                    std::memory_order_release);
                continue;
            }
            StartProbe(index);
        }
    }

    static void StartDetached(DetachedTask task) noexcept {
        task.Start();
    }

    [[nodiscard]] static DetachedTask ProbeEndpoint(
        ProbeGuard probe_guard,
        std::shared_ptr<RpcClient> client,
        std::size_t index,
        std::uint32_t method_id,
        std::chrono::milliseconds timeout) {
        RpcStatus status = RpcStatus::kInternalError;
        try {
            CallOptions options;
            options.timeout = timeout;
            options.idempotent = true;
            options.stop_token =
                probe_guard->probe_stop_source_.get_token();
            const auto result = co_await client->Call(
                method_id,
                std::string{},
                std::move(options));
            status = result.status;
        } catch (...) {
        }

        probe_guard->CompleteProbe(index, status);
    }

    void StartProbe(std::size_t index) noexcept {
        try {
            auto self = shared_from_this();
            std::unique_lock stop_lock(stop_mutex_);
            if (stopped_.load(std::memory_order_acquire)) {
                stop_lock.unlock();
                states_[index].health_probe_in_progress.store(
                    false,
                    std::memory_order_release);
                return;
            }
            ProbeGuard probe_guard(
                std::move(self),
                stop_lock);
            stop_lock.unlock();
            StartDetached(ProbeEndpoint(
                std::move(probe_guard),
                clients_[index],
                index,
                *options_.health_check_method_id,
                options_.health_check_timeout));
        } catch (...) {
            states_[index].health_probe_in_progress.store(
                false,
                std::memory_order_release);
        }
    }

    void CompleteProbe(
        std::size_t index,
        RpcStatus status) noexcept {
        const auto weak_self = weak_from_this();
        (void)executor_.TryPost(
            [weak_self, index, status]() {
                if (const auto self = weak_self.lock()) {
                    self->RecordProbeResult(index, status);
                }
            });
    }

    void RecordProbeResult(
        std::size_t index,
        RpcStatus status) noexcept {
        if (stopped_.load(std::memory_order_acquire) ||
            index >= states_.size()) {
            return;
        }
        states_[index].health_probe_in_progress.store(
            false,
            std::memory_order_release);
        if (status == RpcStatus::kOk) {
            RecordSuccess(index);
        } else {
            RecordFailure(index);
        }
    }

    te::net::EventLoop* loop_;
    EventLoopExecutor executor_;
    ConnectionPoolOptions options_;
    std::vector<std::shared_ptr<RpcClient>> clients_;
    std::vector<te::net::InetAddress> addresses_;
    mutable std::vector<EndpointState> states_;
    std::optional<te::net::TimerId> health_timer_;
    std::size_t next_index_{0};
    std::atomic<bool> stopped_{false};
    const std::thread::id owner_thread_id_;
    std::stop_source probe_stop_source_;
    std::size_t active_probes_{0};
    std::condition_variable probe_cv_;
    std::mutex stop_mutex_;
    std::condition_variable stop_cv_;
    bool stop_started_{false};
    bool stop_complete_{false};
};

ConnectionPool::ConnectionPool(
    te::net::EventLoop* loop,
    std::vector<te::net::InetAddress> endpoints,
    ConnectionPoolOptions options) {
    if (loop == nullptr) {
        throw std::invalid_argument(
            "ConnectionPool requires a non-null EventLoop");
    }
    if (!loop->IsInLoopThread()) {
        throw std::logic_error(
            "ConnectionPool must be constructed on its bound EventLoop");
    }
    if (options.unhealthy_threshold == 0 ||
        options.healthy_threshold == 0) {
        throw std::invalid_argument(
            "ConnectionPool health thresholds must be positive");
    }
    impl_ = std::make_shared<Impl>(
        loop,
        std::move(endpoints),
        std::move(options));
    impl_->StartHealthCheck();
}

ConnectionPool::~ConnectionPool() {
    Stop();
}

void ConnectionPool::Stop() noexcept {
    impl_->Stop();
}

std::shared_ptr<RpcClient> ConnectionPool::SelectClient() {
    return impl_->SelectClient();
}

std::size_t ConnectionPool::HealthyCount() const {
    return impl_->HealthyCount();
}

bool ConnectionPool::IsHealthy(std::size_t index) const {
    return impl_->IsHealthy(index);
}

std::vector<ConnectionPoolEndpointSnapshot>
ConnectionPool::EndpointSnapshots() const {
    return impl_->EndpointSnapshots();
}

void ConnectionPool::MarkHealthy(std::size_t index) {
    impl_->MarkHealthy(index);
}

void ConnectionPool::MarkUnhealthy(std::size_t index) {
    impl_->MarkUnhealthy(index);
}

void ConnectionPool::RecordCallResult(
    std::size_t index,
    RpcStatus status) {
    impl_->RecordCallResult(index, status);
}

te::coro::Task<RpcResult> ConnectionPool::Call(
    std::uint32_t method_id,
    std::string payload) {
    return Call(method_id, std::move(payload), CallOptions{});
}

te::coro::Task<RpcResult> ConnectionPool::Call(
    std::uint32_t method_id,
    std::string payload,
    CallOptions options) {
    auto impl = impl_;
    return Impl::CallImpl(
        std::move(impl),
        method_id,
        std::move(payload),
        std::move(options));
}

}  // namespace te::rpc
