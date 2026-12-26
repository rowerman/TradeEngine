#include "te/rpc/rpc_server.h"

#include "te/coro/async_scope.h"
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
#include <unordered_map>
#include <utility>

namespace te::rpc {
namespace {

struct MethodRegistry {
    std::unordered_map<std::uint32_t, MethodHandler> methods;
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
    const MethodHandler* handler,
    std::string payload,
    RpcFrameHeader header) {
    (void)registry;
    const bool enable_crc32c = HasCrc32c(header.flags);
    try {
        RpcResult result =
            co_await (*handler)(std::move(payload));
        (void)SendResponseSafely(
            channel,
            header.req_id,
            header.method_id,
            result.status,
            result.payload,
            enable_crc32c);
    } catch (const std::exception& error) {
        std::fprintf(
            stderr,
            "RpcServer method %u threw an exception: %s\n",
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
            "RpcServer method %u threw an unknown exception\n",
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

}  // namespace

class RpcServer::Impl final {
public:
    Impl(
        te::net::EventLoop* loop,
        const te::net::InetAddress& listen_addr,
        RpcServerOptions options)
        : loop_(loop),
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
        MethodHandler handler) {
        if (!handler) {
            return false;
        }

        const std::lock_guard lock(registry_mu_);
        if (registry_frozen_) {
            return false;
        }
        const auto result =
            methods_.emplace(method_id, std::move(handler));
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
        if (stopping_) {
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

    void Stop() noexcept {
        const std::lock_guard lifecycle_lock(lifecycle_mu_);
        if (stopping_) {
            return;
        }
        stopping_ = true;

        const bool on_loop = loop_->IsInLoopThread();
        if (!on_loop) {
            try {
                te::coro::SyncWait(scope_.Join());
            } catch (...) {
            }
        }
        InvalidateExecutors();
        DestroyServer();
        {
            const std::lock_guard lock(local_addr_mu_);
            local_addr_ = listen_addr_;
        }
        if (!on_loop) {
            try {
                te::coro::SyncWait(scope_.Join());
            } catch (...) {
            }
        }
        started_.store(false, std::memory_order_release);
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
            EventLoopExecutor* executor =
                FindExecutor(conn->GetLoop());
            if (executor == nullptr || !executor->IsAlive()) {
                conn->ForceClose();
                return;
            }

            auto registry = RegistryForNewConnection();
            auto channel = RpcChannel::Create(
                conn,
                *executor,
                options_.max_frame_size);
            std::weak_ptr<RpcChannel> weak_channel = channel;
            channel->SetRequestHandler(
                [this, weak_channel, registry](
                    const RpcFrameHeader& header,
                    std::string_view payload) {
                    const auto active = weak_channel.lock();
                    if (active) {
                        QueueRequest(
                            active,
                            registry,
                            header,
                            payload);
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
        std::string_view payload) noexcept {
        const bool enable_crc32c = HasCrc32c(header.flags);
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
                header));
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

    te::net::EventLoop* const loop_;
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
    std::unordered_map<std::uint32_t, MethodHandler> methods_;
    bool registry_frozen_{false};
    bool stopping_{false};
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
    return impl_->RegisterMethod(
        method_id,
        std::move(handler));
}

bool RpcServer::Start(int* saved_errno) {
    return impl_->Start(saved_errno);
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

std::size_t RpcServer::RegisteredMethodCount() const noexcept {
    return impl_->RegisteredMethodCount();
}

std::size_t RpcServer::ActiveTaskCount() const noexcept {
    return impl_->ActiveTaskCount();
}

}  // namespace te::rpc
