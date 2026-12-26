#include "te/rpc/rpc_server.h"

#include "te/coro/async_scope.h"
#include "te/coro/executor.h"
#include "te/coro/sync_wait.h"
#include "te/coro/task.h"
#include "te/net/buffer.h"
#include "te/net/event_loop.h"
#include "te/net/tcp_connection.h"
#include "te/net/tcp_server.h"
#include "te/rpc/event_loop_executor.h"

#include <any>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstdio>
#include <exception>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>

namespace te::rpc {
namespace {

struct MethodEntry {
    MethodHandler handler;
    MethodOptions options;
};

struct MethodRegistry {
    std::unordered_map<std::uint32_t, MethodEntry> methods;
};

enum class SwitchBackOutcome {
    kResumedOnLoop,
    kDropped,
};

struct SwitchBackState {
    void Complete(SwitchBackOutcome outcome) noexcept {
        std::coroutine_handle<> continuation;
        {
            const std::lock_guard lock(mu_);
            if (completed_) {
                return;
            }
            completed_ = true;
            resumed_on_loop_ =
                outcome == SwitchBackOutcome::kResumedOnLoop;

            if (posting_thread_ == std::this_thread::get_id()) {
                completed_in_await_ = true;
                return;
            }

            if (suspended_) {
                suspended_ = false;
                continuation = continuation_;
                continuation_ = {};
            }
        }
        if (continuation) {
            continuation.resume();
        }
    }

    std::mutex mu_;
    std::thread::id posting_thread_{};
    std::coroutine_handle<> continuation_{};
    bool suspended_{false};
    bool completed_{false};
    bool completed_in_await_{false};
    bool resumed_on_loop_{false};
};

class SwitchBackToLoopAwaiter {
public:
    SwitchBackToLoopAwaiter(
        std::weak_ptr<LoopAlive> io_loop_alive,
        std::shared_ptr<SwitchBackState> state)
        : io_loop_alive_(std::move(io_loop_alive)),
          state_(std::move(state)) {}

    [[nodiscard]] bool await_ready() const noexcept {
        return false;
    }

    bool await_suspend(
        std::coroutine_handle<> continuation) noexcept {
        const auto state = state_;
        {
            const std::lock_guard lock(state->mu_);
            state->posting_thread_ =
                std::this_thread::get_id();
            state->continuation_ = continuation;
            state->suspended_ = true;
        }

        const bool posted = EventLoopExecutor::TryPost(
            io_loop_alive_,
            [state]() noexcept {
                state->Complete(
                    SwitchBackOutcome::kResumedOnLoop);
            },
            [state]() noexcept {
                state->Complete(SwitchBackOutcome::kDropped);
            });
        if (!posted) {
            state->Complete(SwitchBackOutcome::kDropped);
        }

        const std::lock_guard lock(state->mu_);
        if (state->completed_in_await_) {
            return false;
        }
        state->posting_thread_ = {};
        return true;
    }

    [[nodiscard]] bool await_resume() const noexcept {
        const std::lock_guard lock(state_->mu_);
        return state_->resumed_on_loop_;
    }

private:
    std::weak_ptr<LoopAlive> io_loop_alive_;
    std::shared_ptr<SwitchBackState> state_;
};

bool SendResponseSafely(
    const std::shared_ptr<RpcChannel>& channel,
    std::uint64_t req_id,
    std::uint32_t method_id,
    RpcStatus status,
    std::string_view payload,
    bool enable_crc32c) noexcept {
    try {
        (void)channel->SendResponse(
            req_id,
            method_id,
            status,
            payload,
            enable_crc32c);
        return true;
    } catch (...) {
        return false;
    }
}

te::coro::Task<void> DispatchRequest(
    std::shared_ptr<RpcChannel> channel,
    std::shared_ptr<const MethodRegistry> registry,
    const MethodEntry* method,
    std::string payload,
    RpcFrameHeader header,
    te::coro::Executor* worker_executor,
    std::weak_ptr<LoopAlive> io_loop_alive) {
    (void)registry;
    const bool enable_crc32c = HasCrc32c(header.flags);
    const bool offload =
        method->options.offload_to_worker &&
        worker_executor != nullptr;
    bool on_worker = false;
    std::shared_ptr<SwitchBackState> switch_state;
    RpcResult result{
        RpcStatus::kInternalError,
        {}};

    try {
        if (offload) {
            switch_state =
                std::make_shared<SwitchBackState>();
            co_await te::coro::SwitchTo(*worker_executor);
            on_worker = true;
        }
        result = co_await method->handler(std::move(payload));
    } catch (const std::exception& error) {
        std::fprintf(
            stderr,
            "RpcServer method %u threw an exception: %s\n",
            static_cast<unsigned>(header.method_id),
            error.what());
    } catch (...) {
        std::fprintf(
            stderr,
            "RpcServer method %u threw an unknown exception\n",
            static_cast<unsigned>(header.method_id));
    }

    if (on_worker) {
        const bool resumed_on_loop =
            co_await SwitchBackToLoopAwaiter{
                std::move(io_loop_alive),
                std::move(switch_state)};
        if (!resumed_on_loop) {
            co_return;
        }
    }

    (void)SendResponseSafely(
        channel,
        header.req_id,
        header.method_id,
        result.status,
        result.payload,
        enable_crc32c);
}

}  // namespace

class RpcServer::Impl final {
public:
    static constexpr std::uint64_t kStoppingBit =
        std::uint64_t{1} << 63;
    static constexpr std::uint64_t kAdmitCountMask =
        ~kStoppingBit;

    Impl(
        te::net::EventLoop* loop,
        const te::net::InetAddress& listen_addr,
        RpcServerOptions options)
        : owned_worker_pool_(
              options.worker_pool == nullptr &&
                      options.worker_threads > 0
                  ? std::make_unique<
                        te::coro::ThreadPoolExecutor>(
                        options.worker_threads)
                  : nullptr),
          worker_pool_(
              options.worker_pool != nullptr
                  ? options.worker_pool
                  : owned_worker_pool_.get()),
          loop_(loop),
          base_executor_(loop),
          listen_addr_(listen_addr),
          options_(std::move(options)),
          server_(std::make_unique<te::net::TcpServer>(
              loop_,
              listen_addr_,
              options_.name,
              options_.reuse_port
                  ? te::net::TcpServer::kReusePort
                  : te::net::TcpServer::kNoReusePort)),
          local_addr_(listen_addr_) {
        server_->SetThreadNum(options_.io_threads);
        server_->SetThreadInitCallback(
            [this](te::net::EventLoop* loop) {
                AddExecutor(loop);
            });
        server_->SetConnectionCallback(
            [this](const te::net::TcpConnectionPtr& conn) {
                OnConnection(conn);
            });
        server_->SetMessageCallback(
            [this](
                const te::net::TcpConnectionPtr& conn,
                te::net::Buffer* buffer,
                te::net::Timestamp) {
                OnMessage(conn, buffer);
            });
    }

    ~Impl() {
        Stop();
    }

    bool RegisterMethod(
        std::uint32_t method_id,
        MethodHandler handler,
        MethodOptions method_options) {
        if (!handler) {
            return false;
        }

        const std::lock_guard lock(registry_mu_);
        if (registry_frozen_ || IsStopping()) {
            return false;
        }
        const auto result =
            methods_.emplace(
                method_id,
                MethodEntry{
                    std::move(handler),
                    method_options});
        if (!result.second) {
            return false;
        }
        registered_method_count_.store(
            methods_.size(),
            std::memory_order_release);
        return true;
    }

    bool Start(int* saved_errno) {
        const std::lock_guard lifecycle_lock(lifecycle_mu_);
        if (started_.load(std::memory_order_acquire)) {
            if (saved_errno != nullptr) {
                *saved_errno = 0;
            }
            return true;
        }
        if (IsStopping()) {
            if (saved_errno != nullptr) {
                *saved_errno = ECANCELED;
            }
            errno = ECANCELED;
            return false;
        }

        FreezeRegistry();
        RegistryRollbackGuard rollback(*this);

        if (!server_->Start(saved_errno)) {
            return false;
        }

        const te::net::InetAddress local_addr =
            server_->LocalAddress();
        {
            const std::lock_guard lock(local_addr_mu_);
            local_addr_ = local_addr;
        }
        started_.store(true, std::memory_order_release);
        rollback.Disarm();
        return true;
    }

    te::coro::Task<void> StopAndDrain() {
        const DrainRole role = BeginDrain();
        if (role == DrainRole::kDrained) {
            co_return;
        }
        if (role == DrainRole::kWait) {
            co_await DrainWaiter{*this};
            co_return;
        }

        BeginStopping();
        co_await AdmissionDrainWaiter{*this};
        try {
            co_await scope_.Join();
        } catch (...) {
        }

        if (!loop_->IsInLoopThread()) {
            bool switched = false;
            try {
                co_await te::coro::SwitchTo(base_executor_);
                switched = true;
            } catch (...) {
                switched = false;
            }
            if (!switched) {
                try {
                    loop_->QueueInLoop([this]() noexcept {
                        FinishDrainTeardown();
                        FinishDrain();
                    });
                    co_return;
                } catch (...) {
                    // Fall through only as a last resort when loop_ cannot
                    // accept work.
                }
            }
        }
        FinishDrainTeardown();
        FinishDrain();
    }

    void Stop() noexcept {
        const DrainRole role = BeginDrain();
        if (role == DrainRole::kDrained) {
            return;
        }
        if (role == DrainRole::kWait) {
            std::unique_lock lock(drain_mu_);
            drain_cv_.wait(lock, [this]() {
                return drain_state_ == DrainState::kDrained;
            });
            return;
        }

        BeginStopping();
        {
            std::unique_lock lock(admit_mu_);
            admit_cv_.wait(lock, [this]() {
                return (admit_state_.load(
                            std::memory_order_acquire) &
                        kAdmitCountMask) == 0;
            });
        }

        try {
            te::coro::SyncWait(scope_.Join());
        } catch (...) {
        }
        FinishDrainTeardown();
        FinishDrain();
    }

    [[nodiscard]] bool IsStopping() const noexcept {
        return (admit_state_.load(std::memory_order_acquire) &
                kStoppingBit) != 0;
    }

    [[nodiscard]] bool TryEnterAdmission() noexcept {
        std::uint64_t state =
            admit_state_.load(std::memory_order_acquire);
        while ((state & kStoppingBit) == 0) {
            if (admit_state_.compare_exchange_weak(
                    state,
                    state + 1,
                    std::memory_order_acq_rel,
                    std::memory_order_acquire)) {
                return true;
            }
        }
        return false;
    }

    void LeaveAdmission() noexcept {
        const auto previous = admit_state_.fetch_sub(
            1,
            std::memory_order_acq_rel);
        if ((previous & kStoppingBit) == 0 ||
            (previous & kAdmitCountMask) != 1) {
            return;
        }

        AdmissionDrainWaiter* waiters = nullptr;
        {
            const std::lock_guard lock(admit_mu_);
            admit_cv_.notify_all();
            waiters = std::exchange(
                admission_waiters_,
                nullptr);
        }

        while (waiters != nullptr) {
            auto* next = waiters->next_;
            waiters->Resume();
            waiters = next;
        }
    }

    [[nodiscard]] te::net::InetAddress LocalAddress() const noexcept {
        const std::lock_guard lock(local_addr_mu_);
        return local_addr_;
    }

    [[nodiscard]] bool IsStarted() const noexcept {
        return started_.load(std::memory_order_acquire);
    }

    [[nodiscard]] std::size_t RegisteredMethodCount() const noexcept {
        return registered_method_count_.load(
            std::memory_order_acquire);
    }

    [[nodiscard]] std::size_t ActiveTaskCount() const noexcept {
        return scope_.ActiveCount();
    }

private:
    enum class DrainState {
        kNotStarted,
        kDraining,
        kDrained,
    };

    enum class DrainRole {
        kRunner,
        kWait,
        kDrained,
    };

    class DrainWaiter final {
    public:
        explicit DrainWaiter(Impl& impl) noexcept : impl_(&impl) {}

        [[nodiscard]] bool await_ready() const noexcept {
            const std::lock_guard lock(impl_->drain_mu_);
            return impl_->drain_state_ == DrainState::kDrained;
        }

        [[nodiscard]] bool await_suspend(
            std::coroutine_handle<> continuation) {
            const std::lock_guard lock(impl_->drain_mu_);
            if (impl_->drain_state_ == DrainState::kDrained) {
                return false;
            }
            continuation_ = continuation;
            next_ = impl_->drain_waiters_;
            impl_->drain_waiters_ = this;
            return true;
        }

        void await_resume() const noexcept {}

        void Resume() noexcept {
            const auto continuation =
                std::exchange(continuation_, {});
            te::coro::detail::Trampoline::Resume(continuation);
        }

    private:
        friend class Impl;

        Impl* impl_;
        std::coroutine_handle<> continuation_{};
        DrainWaiter* next_{nullptr};
    };

    class AdmissionDrainWaiter final {
    public:
        explicit AdmissionDrainWaiter(Impl& impl) noexcept
            : impl_(&impl) {}

        [[nodiscard]] bool await_ready() const noexcept {
            return (impl_->admit_state_.load(
                        std::memory_order_acquire) &
                    kAdmitCountMask) == 0;
        }

        [[nodiscard]] bool await_suspend(
            std::coroutine_handle<> continuation) {
            const std::lock_guard lock(impl_->admit_mu_);
            if ((impl_->admit_state_.load(
                     std::memory_order_acquire) &
                 kAdmitCountMask) == 0) {
                return false;
            }
            continuation_ = continuation;
            next_ = impl_->admission_waiters_;
            impl_->admission_waiters_ = this;
            return true;
        }

        void await_resume() const noexcept {}

        void Resume() noexcept {
            const auto continuation =
                std::exchange(continuation_, {});
            te::coro::detail::Trampoline::Resume(continuation);
        }

    private:
        friend class Impl;

        Impl* impl_;
        std::coroutine_handle<> continuation_{};
        AdmissionDrainWaiter* next_{nullptr};
    };

    class AdmissionGuard final {
    public:
        explicit AdmissionGuard(Impl& impl) noexcept : impl_(&impl) {}

        ~AdmissionGuard() {
            impl_->LeaveAdmission();
        }

        AdmissionGuard(const AdmissionGuard&) = delete;
        AdmissionGuard& operator=(const AdmissionGuard&) = delete;

    private:
        Impl* impl_;
    };

    class RegistryRollbackGuard final {
    public:
        explicit RegistryRollbackGuard(Impl& impl)
            : impl_(impl) {}

        ~RegistryRollbackGuard() {
            if (armed_) {
                impl_.RollbackRegistry();
            }
        }

        RegistryRollbackGuard(const RegistryRollbackGuard&) = delete;
        RegistryRollbackGuard& operator=(
            const RegistryRollbackGuard&) = delete;

        void Disarm() noexcept {
            armed_ = false;
        }

    private:
        Impl& impl_;
        bool armed_{true};
    };

    void FreezeRegistry() {
        const std::lock_guard lock(registry_mu_);
        if (registry_frozen_) {
            return;
        }

        auto snapshot = std::make_shared<MethodRegistry>();
        snapshot->methods = methods_;
        registry_snapshot_ = std::move(snapshot);
        registry_frozen_ = true;
    }

    void RollbackRegistry() noexcept {
        const std::lock_guard lock(registry_mu_);
        registry_frozen_ = false;
        registry_snapshot_.reset();
    }

    [[nodiscard]] DrainRole BeginDrain() noexcept {
        const std::lock_guard lock(drain_mu_);
        if (drain_state_ == DrainState::kDrained) {
            return DrainRole::kDrained;
        }
        if (drain_state_ == DrainState::kDraining) {
            return DrainRole::kWait;
        }
        drain_state_ = DrainState::kDraining;
        return DrainRole::kRunner;
    }

    void BeginStopping() noexcept {
        const std::lock_guard lock(lifecycle_mu_);
        (void)admit_state_.fetch_or(
            kStoppingBit,
            std::memory_order_acq_rel);
    }

    void FinishDrainTeardown() noexcept {
        InvalidateExecutors();
        DestroyServer();
        if (owned_worker_pool_) {
            owned_worker_pool_->Stop();
        }
        {
            const std::lock_guard lock(local_addr_mu_);
            local_addr_ = listen_addr_;
        }
        started_.store(false, std::memory_order_release);
    }

    void FinishDrain() noexcept {
        DrainWaiter* waiters = nullptr;
        {
            const std::lock_guard lock(drain_mu_);
            drain_state_ = DrainState::kDrained;
            waiters = std::exchange(drain_waiters_, nullptr);
            drain_cv_.notify_all();
        }

        while (waiters != nullptr) {
            auto* next = waiters->next_;
            waiters->Resume();
            waiters = next;
        }
    }

    [[nodiscard]] std::shared_ptr<const MethodRegistry>
    RegistryForNewConnection() {
        const std::lock_guard lock(registry_mu_);
        return registry_snapshot_;
    }

    void AddExecutor(te::net::EventLoop* loop) {
        auto executor =
            std::make_unique<EventLoopExecutor>(loop);
        const std::lock_guard lock(executors_mu_);
        executors_.emplace(loop, std::move(executor));
    }

    [[nodiscard]] EventLoopExecutor* FindExecutor(
        te::net::EventLoop* loop) const noexcept {
        const std::lock_guard lock(executors_mu_);
        const auto executor = executors_.find(loop);
        return executor == executors_.end()
            ? nullptr
            : executor->second.get();
    }

    void InvalidateExecutors() noexcept {
        const std::lock_guard lock(executors_mu_);
        for (auto& entry : executors_) {
            entry.second->Invalidate();
        }
    }

    void DestroyServer() noexcept {
        if (!server_) {
            return;
        }
        if (loop_->IsInLoopThread()) {
            server_.reset();
            return;
        }

        std::mutex wait_mu;
        std::condition_variable wait_cv;
        bool destroyed = false;
        loop_->RunInLoop([this, &wait_mu, &wait_cv, &destroyed]() {
            server_.reset();
            const std::lock_guard lock(wait_mu);
            destroyed = true;
            wait_cv.notify_one();
        });
        std::unique_lock lock(wait_mu);
        wait_cv.wait(lock, [&destroyed]() { return destroyed; });
    }

    void OnConnection(
        const te::net::TcpConnectionPtr& conn) {
        if (!conn) {
            return;
        }

        if (conn->Connected()) {
            if (!TryEnterAdmission()) {
                conn->ForceClose();
                return;
            }
            const AdmissionGuard admission_guard(*this);

            EventLoopExecutor* executor =
                FindExecutor(conn->GetLoop());
            if (executor == nullptr || !executor->IsAlive()) {
                conn->ForceClose();
                return;
            }

            auto registry = RegistryForNewConnection();
            const auto io_loop_alive =
                executor->AliveToken();
            auto channel = RpcChannel::Create(
                conn,
                *executor,
                options_.max_frame_size);
            std::weak_ptr<RpcChannel> weak_channel = channel;
            channel->SetRequestHandler(
                [this,
                 weak_channel,
                 registry,
                 io_loop_alive](
                    const RpcFrameHeader& header,
                    std::string_view payload) {
                    const auto active = weak_channel.lock();
                    if (active) {
                        QueueRequest(
                            active,
                            registry,
                            header,
                            payload,
                            worker_pool_,
                            io_loop_alive);
                    }
                });
            conn->SetContext(std::move(channel));
            return;
        }

        auto* context = std::any_cast<
            std::shared_ptr<RpcChannel>>(
            conn->GetMutableContext());
        if (context == nullptr) {
            return;
        }
        auto channel = std::move(*context);
        conn->SetContext(std::any{});
        channel->OnClose(conn);
    }

    void OnMessage(
        const te::net::TcpConnectionPtr& conn,
        te::net::Buffer* buffer) {
        if (!conn || buffer == nullptr) {
            return;
        }
        const auto* context = std::any_cast<
            std::shared_ptr<RpcChannel>>(
            conn->GetMutableContext());
        if (context != nullptr && *context) {
            (*context)->OnMessage(conn, buffer);
        }
    }

    void QueueRequest(
        const std::shared_ptr<RpcChannel>& channel,
        const std::shared_ptr<const MethodRegistry>& registry,
        const RpcFrameHeader& header,
        std::string_view payload,
        te::coro::Executor* worker_executor,
        const std::weak_ptr<LoopAlive>& io_loop_alive) noexcept {
        const bool enable_crc32c = HasCrc32c(header.flags);
        if (!TryEnterAdmission()) {
            (void)SendResponseSafely(
                channel,
                header.req_id,
                header.method_id,
                RpcStatus::kOverloaded,
                {},
                enable_crc32c);
            return;
        }
        const AdmissionGuard admission_guard(*this);

        try {
            const auto method = registry->methods.find(
                header.method_id);
            if (method == registry->methods.end()) {
                (void)SendResponseSafely(
                    channel,
                    header.req_id,
                    header.method_id,
                    RpcStatus::kMethodNotFound,
                    {},
                    enable_crc32c);
                return;
            }

            scope_.Spawn(DispatchRequest(
                channel,
                registry,
                &method->second,
                std::string(payload),
                header,
                worker_executor,
                io_loop_alive));
        } catch (const std::exception& error) {
            std::fprintf(
                stderr,
                "RpcServer failed to dispatch method %u: %s\n",
                static_cast<unsigned>(header.method_id),
                error.what());
            (void)SendResponseSafely(
                channel,
                header.req_id,
                header.method_id,
                RpcStatus::kInternalError,
                {},
                enable_crc32c);
        } catch (...) {
            std::fprintf(
                stderr,
                "RpcServer failed to dispatch method %u\n",
                static_cast<unsigned>(header.method_id));
            (void)SendResponseSafely(
                channel,
                header.req_id,
                header.method_id,
                RpcStatus::kInternalError,
                {},
                enable_crc32c);
        }
    }

    std::unique_ptr<te::coro::ThreadPoolExecutor>
        owned_worker_pool_;
    te::coro::ThreadPoolExecutor* const worker_pool_;
    te::net::EventLoop* const loop_;
    EventLoopExecutor base_executor_;
    const te::net::InetAddress listen_addr_;
    const RpcServerOptions options_;
    std::shared_ptr<const MethodRegistry> registry_snapshot_;
    std::unique_ptr<te::net::TcpServer> server_;
    mutable std::mutex local_addr_mu_;
    te::net::InetAddress local_addr_;

    // Executors must outlive channels held by completed or active tasks.
    mutable std::mutex executors_mu_;
    std::unordered_map<
        te::net::EventLoop*,
        std::unique_ptr<EventLoopExecutor>> executors_;
    te::coro::AsyncScope scope_;

    std::mutex lifecycle_mu_;
    std::mutex registry_mu_;
    std::unordered_map<std::uint32_t, MethodEntry> methods_;
    bool registry_frozen_{false};

    std::atomic<std::uint64_t> admit_state_{0};
    std::mutex admit_mu_;
    std::condition_variable admit_cv_;
    AdmissionDrainWaiter* admission_waiters_{nullptr};

    mutable std::mutex drain_mu_;
    std::condition_variable drain_cv_;
    DrainState drain_state_{DrainState::kNotStarted};
    DrainWaiter* drain_waiters_{nullptr};

    std::atomic<bool> started_{false};
    std::atomic<std::size_t> registered_method_count_{0};
};

RpcServer::RpcServer(
    te::net::EventLoop* loop,
    const te::net::InetAddress& listen_addr,
    RpcServerOptions options) {
    if (loop == nullptr) {
        throw std::invalid_argument(
            "RpcServer requires a non-null EventLoop");
    }
    if (options.max_frame_size < kFrameHeaderSize ||
        options.max_frame_size > kMaxFrameSize) {
        throw std::invalid_argument(
            "RpcServer max_frame_size is out of range");
    }
    impl_ = std::make_unique<Impl>(
        loop,
        listen_addr,
        std::move(options));
}

RpcServer::~RpcServer() = default;

bool RpcServer::RegisterMethod(
    std::uint32_t method_id,
    MethodHandler handler) {
    return RegisterMethod(
        method_id,
        std::move(handler),
        MethodOptions{});
}

bool RpcServer::RegisterMethod(
    std::uint32_t method_id,
    MethodHandler handler,
    MethodOptions method_options) {
    return impl_->RegisterMethod(
        method_id,
        std::move(handler),
        method_options);
}

bool RpcServer::Start(int* saved_errno) {
    return impl_->Start(saved_errno);
}

te::coro::Task<void> RpcServer::StopAndDrain() {
    return impl_->StopAndDrain();
}

void RpcServer::Stop() noexcept {
    impl_->Stop();
}

te::net::InetAddress RpcServer::LocalAddress() const noexcept {
    return impl_->LocalAddress();
}

bool RpcServer::IsStarted() const noexcept {
    return impl_->IsStarted();
}

bool RpcServer::IsStopping() const noexcept {
    return impl_->IsStopping();
}

std::size_t RpcServer::RegisteredMethodCount() const noexcept {
    return impl_->RegisteredMethodCount();
}

std::size_t RpcServer::ActiveTaskCount() const noexcept {
    return impl_->ActiveTaskCount();
}

}  // namespace te::rpc
