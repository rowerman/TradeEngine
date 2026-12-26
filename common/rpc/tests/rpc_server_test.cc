#include "te/rpc/rpc_server.h"

#include "te/coro/sync_wait.h"
#include "te/coro/task.h"
#include "te/net/event_loop.h"
#include "te/net/event_loop_thread.h"
#include "te/net/inet_address.h"
#include "te/net/tcp_client.h"
#include "te/net/tcp_connection.h"
#include "te/rpc/event_loop_executor.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;
using te::rpc::CallOptions;
using te::rpc::MethodHandler;
using te::rpc::RpcChannel;
using te::rpc::RpcResult;
using te::rpc::RpcServer;
using te::rpc::RpcServerOptions;
using te::rpc::RpcStatus;

constexpr std::uint32_t kEchoMethod = 1;
constexpr std::uint32_t kRuntimeErrorMethod = 2;
constexpr std::uint32_t kUnknownExceptionMethod = 3;
constexpr std::uint32_t kAsyncRuntimeErrorMethod = 4;
constexpr std::uint32_t kSlowOffloadMethod = 5;
constexpr std::uint32_t kFastInlineMethod = 6;
constexpr std::uint32_t kOffloadRuntimeErrorMethod = 7;
constexpr std::uint32_t kOffloadUnknownExceptionMethod = 8;
constexpr std::uint32_t kExternalPoolMethod = 9;
constexpr std::uint32_t kLoopStopOffloadMethod = 10;
constexpr std::uint32_t kStoppedPoolMethod = 11;
constexpr std::uint32_t kUnknownMethod = 0xFFFFU;

bool Check(bool condition, const char* message) {
    if (!condition) {
        std::fprintf(
            stderr,
            "rpc_server_test failed: %s\n",
            message);
        return false;
    }
    return true;
}

class TestDeadline {
public:
    explicit TestDeadline(const char* name)
        : thread_([this, name]() {
              std::unique_lock lock(mu_);
              if (!cv_.wait_for(
                      lock,
                      std::chrono::seconds{90},
                      [this]() { return finished_; })) {
                  std::fprintf(
                      stderr,
                      "rpc_server_test timed out: %s\n",
                      name);
                  std::_Exit(1);
              }
          }) {}

    ~TestDeadline() {
        {
            const std::lock_guard lock(mu_);
            finished_ = true;
        }
        cv_.notify_one();
    }

    TestDeadline(const TestDeadline&) = delete;
    TestDeadline& operator=(const TestDeadline&) = delete;

private:
    std::mutex mu_;
    std::condition_variable cv_;
    bool finished_{false};
    std::jthread thread_;
};

template <typename Predicate>
bool WaitUntil(
    Predicate&& predicate,
    std::chrono::milliseconds timeout) {
    const auto deadline = Clock::now() + timeout;
    while (!predicate()) {
        if (Clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(
            std::chrono::milliseconds{1});
    }
    return true;
}

class Fd {
public:
    explicit Fd(int value) noexcept : value_(value) {}

    ~Fd() {
        Close();
    }

    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;

    void Close() noexcept {
        if (value_ >= 0) {
            ::close(value_);
            value_ = -1;
        }
    }

    [[nodiscard]] int Get() const noexcept {
        return value_;
    }

private:
    int value_;
};

class ServerFixture {
public:
    explicit ServerFixture(
        RpcServerOptions options = {},
        std::function<void(RpcServer&)> configure = {})
        : thread_(nullptr, "RpcServerTest"),
          loop_(thread_.StartLoop()),
          server_(std::make_unique<RpcServer>(
              loop_,
              te::net::InetAddress(0, true, false),
              std::move(options))) {
        if (configure) {
            configure(*server_);
        }
        int saved_errno = 0;
        healthy_ = server_->Start(&saved_errno);
        if (healthy_) {
            port_ = server_->LocalAddress().Port();
        }
    }

    ~ServerFixture() {
        server_->Stop();
    }

    [[nodiscard]] bool Healthy() const noexcept {
        return healthy_;
    }

    [[nodiscard]] std::uint16_t Port() const noexcept {
        return port_;
    }

    [[nodiscard]] RpcServer& Server() noexcept {
        return *server_;
    }

    [[nodiscard]] te::net::EventLoop* BaseLoop() noexcept {
        return loop_;
    }

private:
    te::net::EventLoopThread thread_;
    te::net::EventLoop* loop_;
    std::unique_ptr<RpcServer> server_;
    bool healthy_{false};
    std::uint16_t port_{0};
};

struct ClientState {
    std::mutex mu;
    std::shared_ptr<RpcChannel> channel;
};

class LoopbackClient {
public:
    LoopbackClient(
        te::net::EventLoop* loop,
        te::rpc::EventLoopExecutor& executor,
        std::uint16_t port,
        std::string name)
        : state_(std::make_shared<ClientState>()),
          client_(std::make_unique<te::net::TcpClient>(
              loop,
              te::net::InetAddress("127.0.0.1", port, false),
              std::move(name))) {
        client_->SetConnectionCallback(
            [state = state_, &executor](
                const te::net::TcpConnectionPtr& conn) {
                if (conn->Connected()) {
                    auto channel = RpcChannel::Create(
                        conn,
                        executor);
                    const std::lock_guard lock(state->mu);
                    state->channel = std::move(channel);
                    return;
                }

                std::shared_ptr<RpcChannel> channel;
                {
                    const std::lock_guard lock(state->mu);
                    channel = std::move(state->channel);
                }
                if (channel) {
                    channel->OnClose(conn);
                }
            });
        client_->SetMessageCallback(
            [state = state_](
                const te::net::TcpConnectionPtr& conn,
                te::net::Buffer* buffer,
                te::net::Timestamp) {
                std::shared_ptr<RpcChannel> channel;
                {
                    const std::lock_guard lock(state->mu);
                    channel = state->channel;
                }
                if (channel) {
                    channel->OnMessage(conn, buffer);
                }
            });
        client_->Connect();
        connected_ = WaitUntil(
            [this]() {
                const std::lock_guard lock(state_->mu);
                return state_->channel != nullptr &&
                       state_->channel->Connection() != nullptr;
            },
            std::chrono::seconds{10});
    }

    ~LoopbackClient() {
        Close();
    }

    LoopbackClient(const LoopbackClient&) = delete;
    LoopbackClient& operator=(const LoopbackClient&) = delete;

    [[nodiscard]] bool Connected() const noexcept {
        return connected_;
    }

    [[nodiscard]] std::shared_ptr<RpcChannel> Channel() const {
        const std::lock_guard lock(state_->mu);
        return state_->channel;
    }

    void Close() noexcept {
        if (!client_) {
            return;
        }

        auto channel = Channel();
        if (channel) {
            if (const auto connection = channel->Connection()) {
                connection->ForceClose();
            }
        }
        (void)WaitUntil(
            [this]() { return Channel() == nullptr; },
            std::chrono::seconds{10});
        client_.reset();
    }

private:
    std::shared_ptr<ClientState> state_;
    std::unique_ptr<te::net::TcpClient> client_;
    bool connected_{false};
};

MethodHandler EchoHandler() {
    return [](std::string payload)
        -> te::coro::Task<RpcResult> {
        co_return RpcResult{
            RpcStatus::kOk,
            std::move(payload)};
    };
}

MethodHandler RuntimeErrorHandler() {
    return [](std::string) -> te::coro::Task<RpcResult> {
        throw std::runtime_error("expected runtime error");
    };
}

MethodHandler UnknownExceptionHandler() {
    return [](std::string) -> te::coro::Task<RpcResult> {
        throw 42;
        co_return RpcResult{};
    };
}

MethodHandler AsyncRuntimeErrorHandler(
    te::rpc::EventLoopExecutor& executor) {
    return [&executor](
               std::string) -> te::coro::Task<RpcResult> {
        co_await te::rpc::AsyncSleep(
            executor,
            std::chrono::milliseconds{5});
        throw std::runtime_error("expected async runtime error");
    };
}

bool TestRegistrationAndLifecycle() {
    TestDeadline deadline{"registration and lifecycle"};

    te::net::EventLoop loop;
    const te::net::InetAddress address(0, true, false);
    bool null_loop_rejected = false;
    try {
        RpcServer invalid(nullptr, address);
        (void)invalid;
    } catch (const std::invalid_argument&) {
        null_loop_rejected = true;
    }

    RpcServerOptions too_small_options;
    too_small_options.max_frame_size =
        te::rpc::kFrameHeaderSize - 1;
    bool small_frame_rejected = false;
    try {
        RpcServer invalid(&loop, address, too_small_options);
        (void)invalid;
    } catch (const std::invalid_argument&) {
        small_frame_rejected = true;
    }

    RpcServerOptions too_large_options;
    too_large_options.max_frame_size =
        te::rpc::kMaxFrameSize + 1;
    bool large_frame_rejected = false;
    try {
        RpcServer invalid(&loop, address, too_large_options);
        (void)invalid;
    } catch (const std::invalid_argument&) {
        large_frame_rejected = true;
    }

    bool stack_server_clean = false;
    {
        RpcServer server(&loop, address);
        stack_server_clean =
            Check(
                server.RegisterMethod(
                    kEchoMethod,
                    EchoHandler()),
                "register method before Start") &&
            Check(
                !server.RegisterMethod(
                    kEchoMethod,
                    EchoHandler()),
                "duplicate method registration was accepted") &&
            Check(
                !server.RegisterMethod(
                    kRuntimeErrorMethod,
                    MethodHandler{}),
                "null handler was accepted") &&
            Check(
                server.RegisteredMethodCount() == 1,
                "registered method count changed for rejected handlers");
    }

    te::net::EventLoopThread thread(
        nullptr,
        "RpcServerRegistration");
    RpcServer server(
        thread.StartLoop(),
        address);
    const bool registered =
        server.RegisterMethod(
            kEchoMethod,
            EchoHandler());
    int saved_errno = -1;
    const bool started = server.Start(&saved_errno);
    int idempotent_errno = EADDRINUSE;
    const bool started_again =
        server.Start(&idempotent_errno);
    const bool rejected_after_start =
        !server.RegisterMethod(
            kRuntimeErrorMethod,
            RuntimeErrorHandler());
    const bool started_before_stop = server.IsStarted();
    server.Stop();

    return Check(
               null_loop_rejected,
               "null EventLoop was not rejected") &&
           Check(
               small_frame_rejected,
               "undersized max_frame_size was not rejected") &&
           Check(
               large_frame_rejected,
               "oversized max_frame_size was not rejected") &&
           stack_server_clean &&
           Check(registered, "register method before Start failed") &&
           Check(started, "initial Start failed") &&
           Check(saved_errno == 0, "successful Start did not clear errno") &&
           Check(started_again, "idempotent Start failed") &&
           Check(
               idempotent_errno == 0,
               "idempotent Start did not clear errno") &&
           Check(
               started_before_stop,
               "server did not report its started state") &&
           Check(
               server.RegisteredMethodCount() == 1,
               "registration after Start changed method count") &&
           Check(
               rejected_after_start,
               "registration after Start succeeded") &&
           Check(
               !server.IsStarted(),
               "Stop did not clear started state");
}

bool TestStartFailureCanRetry() {
    TestDeadline deadline{"non-fatal Start failure"};

    Fd listener(
        ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
    if (!Check(listener.Get() >= 0, "create occupied socket")) {
        return false;
    }

    int reuse = 1;
    if (!Check(
            ::setsockopt(
                listener.Get(),
                SOL_SOCKET,
                SO_REUSEADDR,
                &reuse,
                sizeof(reuse)) == 0,
            "configure occupied socket")) {
        return false;
    }

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    if (!Check(
            ::bind(
                listener.Get(),
                reinterpret_cast<const sockaddr*>(&address),
                sizeof(address)) == 0,
            "bind occupied socket") ||
        !Check(
            ::listen(listener.Get(), 1) == 0,
            "listen on occupied socket")) {
        return false;
    }

    socklen_t length = sizeof(address);
    if (!Check(
            ::getsockname(
                listener.Get(),
                reinterpret_cast<sockaddr*>(&address),
                &length) == 0,
            "discover occupied port")) {
        return false;
    }

    te::net::EventLoopThread thread(
        nullptr,
        "RpcServerStartFailure");
    RpcServer server(
        thread.StartLoop(),
        te::net::InetAddress(
            "127.0.0.1",
            ntohs(address.sin_port),
            false));
    if (!Check(
            server.RegisterMethod(
                kEchoMethod,
                EchoHandler()),
            "register method before failed Start")) {
        return false;
    }

    int saved_errno = 0;
    const bool failed = !server.Start(&saved_errno);
    const bool unstarted = !server.IsStarted();
    const bool retry_registration =
        server.RegisterMethod(
            kRuntimeErrorMethod,
            RuntimeErrorHandler());

    listener.Close();
    const bool retried = server.Start();
    bool retry_method_served = false;
    if (retried) {
        te::net::EventLoopThread client_thread(
            nullptr,
            "RpcServerStartFailureClient");
        te::net::EventLoop* client_loop =
            client_thread.StartLoop();
        te::rpc::EventLoopExecutor client_executor(client_loop);
        {
            LoopbackClient client(
                client_loop,
                client_executor,
                server.LocalAddress().Port(),
                "RpcServerStartFailureConnection");
            if (client.Connected()) {
                CallOptions options;
                options.timeout = std::chrono::seconds{10};
                const RpcResult result =
                    te::coro::SyncWait(
                        client.Channel()->Call(
                            kRuntimeErrorMethod,
                            "registered after failed Start",
                            options));
                retry_method_served =
                    result.status == RpcStatus::kInternalError;
            }
        }
        client_executor.Invalidate();
    }
    server.Stop();

    return Check(failed, "occupied port did not fail Start") &&
           Check(
               saved_errno == EADDRINUSE,
               "failed Start did not preserve EADDRINUSE") &&
           Check(
               unstarted,
               "failed Start marked server as started") &&
           Check(
               retry_registration,
               "registration was not re-enabled after failed Start") &&
           Check(
               retried,
               "Start was not retryable after bind failure") &&
           Check(
               retry_method_served,
               "rebuilt registry did not serve method registered after failure");
}

bool TestUnknownMethodAndExceptionIsolation() {
    TestDeadline deadline{"unknown method and exception isolation"};
    bool configured = true;
    ServerFixture fixture(
        {},
        [&configured](RpcServer& server) {
            configured =
                server.RegisterMethod(
                    kEchoMethod,
                    EchoHandler()) &&
                server.RegisterMethod(
                    kRuntimeErrorMethod,
                    RuntimeErrorHandler()) &&
                server.RegisterMethod(
                    kUnknownExceptionMethod,
                    UnknownExceptionHandler());
        });
    if (!Check(configured, "register initial methods") ||
        !Check(fixture.Healthy(), "start RpcServer")) {
        return false;
    }

    RpcServer& server = fixture.Server();

    te::net::EventLoopThread client_thread(
        nullptr,
        "RpcServerExceptionClient");
    te::net::EventLoop* client_loop =
        client_thread.StartLoop();
    te::rpc::EventLoopExecutor client_executor(client_loop);
    LoopbackClient client(
        client_loop,
        client_executor,
        fixture.Port(),
        "RpcServerExceptionClientConnection");
    if (!Check(client.Connected(), "connect RPC client")) {
        return false;
    }

    CallOptions options;
    options.timeout = std::chrono::seconds{10};
    const auto channel = client.Channel();
    const RpcResult unknown = te::coro::SyncWait(
        channel->Call(kUnknownMethod, "missing", options));
    const RpcResult runtime_error = te::coro::SyncWait(
        channel->Call(kRuntimeErrorMethod, "runtime", options));
    const RpcResult unknown_exception = te::coro::SyncWait(
        channel->Call(kUnknownExceptionMethod, "unknown", options));
    const RpcResult healthy = te::coro::SyncWait(
        channel->Call(kEchoMethod, "still healthy", options));
    const bool tasks_drained = WaitUntil(
        [&server]() { return server.ActiveTaskCount() == 0; },
        std::chrono::seconds{10});

    client.Close();
    client_executor.Invalidate();

    return Check(
               unknown.status == RpcStatus::kMethodNotFound,
               "unknown method did not return MethodNotFound") &&
           Check(
               runtime_error.status == RpcStatus::kInternalError,
               "std exception did not return InternalError") &&
           Check(
               unknown_exception.status == RpcStatus::kInternalError,
               "non-std exception did not return InternalError") &&
           Check(
               healthy.status == RpcStatus::kOk &&
                   healthy.payload == "still healthy",
               "server did not remain healthy after exceptions") &&
           Check(
               tasks_drained,
               "dispatched tasks did not drain");
}

bool TestAsyncExceptionIsolation() {
    TestDeadline deadline{"async exception isolation"};

    te::net::EventLoopThread async_thread(
        nullptr,
        "RpcServerAsyncException");
    te::rpc::EventLoopExecutor async_executor(
        async_thread.StartLoop());
    bool configured = true;
    ServerFixture fixture(
        {},
        [&configured, &async_executor](RpcServer& server) {
            configured =
                server.RegisterMethod(
                    kEchoMethod,
                    EchoHandler()) &&
                server.RegisterMethod(
                    kAsyncRuntimeErrorMethod,
                    AsyncRuntimeErrorHandler(async_executor));
        });
    if (!Check(configured, "register async exception methods") ||
        !Check(fixture.Healthy(), "start async exception server")) {
        async_executor.Invalidate();
        return false;
    }

    RpcServer& server = fixture.Server();
    te::net::EventLoopThread client_thread(
        nullptr,
        "RpcServerAsyncExceptionClient");
    te::net::EventLoop* client_loop =
        client_thread.StartLoop();
    te::rpc::EventLoopExecutor client_executor(client_loop);
    LoopbackClient client(
        client_loop,
        client_executor,
        fixture.Port(),
        "RpcServerAsyncExceptionConnection");

    RpcResult async_error{
        RpcStatus::kConnectionClosed,
        {}};
    RpcResult healthy{
        RpcStatus::kConnectionClosed,
        {}};
    if (client.Connected()) {
        CallOptions options;
        options.timeout = std::chrono::seconds{10};
        async_error = te::coro::SyncWait(
            client.Channel()->Call(
                kAsyncRuntimeErrorMethod,
                "async runtime",
                options));
        healthy = te::coro::SyncWait(
            client.Channel()->Call(
                kEchoMethod,
                "still healthy",
                options));
    }
    const bool tasks_drained = WaitUntil(
        [&server]() { return server.ActiveTaskCount() == 0; },
        std::chrono::seconds{10});

    client.Close();
    client_executor.Invalidate();
    async_executor.Invalidate();

    return Check(client.Connected(), "connect async RPC client") &&
           Check(
               async_error.status == RpcStatus::kInternalError,
               "async std exception did not return InternalError") &&
           Check(
               healthy.status == RpcStatus::kOk &&
                   healthy.payload == "still healthy",
               "server did not remain healthy after async exception") &&
           Check(
               tasks_drained,
               "async exception task did not drain");
}

bool TestOffloadedSlowRpcDoesNotBlockSameLoop() {
    TestDeadline deadline{"offloaded slow RPC isolation"};
    RpcServerOptions options;
    options.io_threads = 0;
    options.worker_threads = 2;

    std::mutex state_mu;
    std::condition_variable state_cv;
    bool slow_started = false;
    bool io_thread_consistent = true;
    std::thread::id io_thread{};
    std::thread::id worker_thread{};
    std::atomic<bool> slow_finished{false};

    const MethodHandler slow_handler =
        [&](std::string payload) -> te::coro::Task<RpcResult> {
        {
            const std::lock_guard lock(state_mu);
            worker_thread = std::this_thread::get_id();
            slow_started = true;
            state_cv.notify_all();
        }
        std::this_thread::sleep_for(
            std::chrono::milliseconds{50});
        slow_finished.store(true, std::memory_order_release);
        co_return RpcResult{
            RpcStatus::kOk,
            std::move(payload)};
    };
    const MethodHandler fast_handler =
        [&](std::string payload) -> te::coro::Task<RpcResult> {
        {
            const auto current = std::this_thread::get_id();
            const std::lock_guard lock(state_mu);
            if (io_thread == std::thread::id{}) {
                io_thread = current;
            } else if (io_thread != current) {
                io_thread_consistent = false;
            }
        }
        co_return RpcResult{
            RpcStatus::kOk,
            std::move(payload)};
    };

    bool configured = true;
    ServerFixture fixture(
        options,
        [&configured, &slow_handler, &fast_handler](
            RpcServer& server) {
            configured =
                server.RegisterMethod(
                    kSlowOffloadMethod,
                    slow_handler,
                    te::rpc::MethodOptions{
                        .offload_to_worker = true}) &&
                server.RegisterMethod(
                    kFastInlineMethod,
                    fast_handler);
        });
    if (!Check(configured, "register offload test methods") ||
        !Check(fixture.Healthy(), "start offload test server")) {
        return false;
    }

    te::net::EventLoopThread client_thread(
        nullptr,
        "RpcServerOffloadClient");
    te::net::EventLoop* client_loop =
        client_thread.StartLoop();
    te::rpc::EventLoopExecutor client_executor(client_loop);
    LoopbackClient client(
        client_loop,
        client_executor,
        fixture.Port(),
        "RpcServerOffloadConnection");
    if (!Check(client.Connected(), "connect offload RPC client")) {
        return false;
    }

    const auto channel = client.Channel();
    CallOptions call_options;
    call_options.timeout = std::chrono::seconds{10};
    const RpcResult initial = te::coro::SyncWait(
        channel->Call(
            kFastInlineMethod,
            "io probe",
            call_options));

    RpcResult slow_result{
        RpcStatus::kConnectionClosed,
        {}};
    std::thread slow_caller([&]() {
        slow_result = te::coro::SyncWait(
            channel->Call(
                kSlowOffloadMethod,
                "slow",
                call_options));
    });

    const bool worker_started = WaitUntil(
        [&state_mu, &state_cv, &slow_started]() {
            std::unique_lock lock(state_mu);
            return state_cv.wait_for(
                       lock,
                       std::chrono::milliseconds{1},
                       [&slow_started]() {
                           return slow_started;
                       });
        },
        std::chrono::seconds{10});

    const auto fast_start = Clock::now();
    RpcResult fast_result{
        RpcStatus::kConnectionClosed,
        {}};
    bool fast_call_returned = false;
    try {
        fast_result = te::coro::SyncWait(
            channel->Call(
                kFastInlineMethod,
                "fast",
                call_options));
        fast_call_returned = true;
    } catch (...) {
    }
    const auto fast_latency = Clock::now() - fast_start;
    const double fast_latency_ms =
        std::chrono::duration<double, std::milli>(
            fast_latency)
            .count();
    const bool completed_while_slow_running =
        !slow_finished.load(std::memory_order_acquire);
    slow_caller.join();

    const RpcResult final_probe = te::coro::SyncWait(
        channel->Call(
            kFastInlineMethod,
            "final IO probe",
            call_options));
    const bool tasks_drained = WaitUntil(
        [&server = fixture.Server()]() {
            return server.ActiveTaskCount() == 0;
        },
        std::chrono::seconds{10});

    std::thread::id local_io_thread{};
    std::thread::id local_worker_thread{};
    bool local_io_thread_consistent = false;
    {
        const std::lock_guard lock(state_mu);
        local_io_thread = io_thread;
        local_worker_thread = worker_thread;
        local_io_thread_consistent = io_thread_consistent;
    }

    std::fprintf(
        stderr,
        "F2.2 same-connection fast RPC latency: %.3f ms\n",
        fast_latency_ms);

    client.Close();
    client_executor.Invalidate();

    return Check(worker_started, "offloaded handler did not start") &&
           Check(
               fast_call_returned &&
                   fast_result.status == RpcStatus::kOk &&
                   fast_result.payload == "fast",
               "fast RPC did not complete while slow RPC was active") &&
           Check(
               fast_latency < std::chrono::milliseconds{20},
               "fast RPC waited for the slow worker handler") &&
           Check(
               completed_while_slow_running,
               "fast RPC completed only after the slow handler finished") &&
           Check(
               slow_result.status == RpcStatus::kOk &&
                   slow_result.payload == "slow",
               "slow RPC response failed") &&
           Check(
               initial.status == RpcStatus::kOk &&
                   final_probe.status == RpcStatus::kOk,
               "server did not remain responsive after offload") &&
           Check(
               local_io_thread_consistent,
               "inline methods ran on different IO threads") &&
           Check(
               local_worker_thread != std::thread::id{} &&
                   local_worker_thread != local_io_thread,
               "offloaded handler did not run on a worker thread") &&
           Check(tasks_drained, "offloaded task did not drain");
}

bool TestOffloadedExceptionsAreIsolated() {
    TestDeadline deadline{"offloaded exception isolation"};
    RpcServerOptions options;
    options.worker_threads = 2;

    std::mutex state_mu;
    std::thread::id io_thread{};
    std::thread::id worker_thread{};
    const MethodHandler inline_handler =
        [&](std::string payload) -> te::coro::Task<RpcResult> {
        const std::lock_guard lock(state_mu);
        io_thread = std::this_thread::get_id();
        co_return RpcResult{
            RpcStatus::kOk,
            std::move(payload)};
    };
    const MethodHandler throwing_handler =
        [&](std::string payload) -> te::coro::Task<RpcResult> {
        {
            const std::lock_guard lock(state_mu);
            worker_thread = std::this_thread::get_id();
        }
        if (payload == "unknown") {
            throw 42;
        }
        throw std::runtime_error(
            "expected offloaded runtime error");
        co_return RpcResult{};
    };

    bool configured = true;
    ServerFixture fixture(
        options,
        [&configured,
         &inline_handler,
         &throwing_handler](RpcServer& server) {
            const te::rpc::MethodOptions offload{
                .offload_to_worker = true};
            configured =
                server.RegisterMethod(
                    kFastInlineMethod,
                    inline_handler) &&
                server.RegisterMethod(
                    kOffloadRuntimeErrorMethod,
                    throwing_handler,
                    offload) &&
                server.RegisterMethod(
                    kOffloadUnknownExceptionMethod,
                    throwing_handler,
                    offload);
        });
    if (!Check(configured, "register offloaded throwing methods") ||
        !Check(fixture.Healthy(), "start offloaded exception server")) {
        return false;
    }

    te::net::EventLoopThread client_thread(
        nullptr,
        "RpcServerOffloadExceptionClient");
    te::net::EventLoop* client_loop =
        client_thread.StartLoop();
    te::rpc::EventLoopExecutor client_executor(client_loop);
    LoopbackClient client(
        client_loop,
        client_executor,
        fixture.Port(),
        "RpcServerOffloadExceptionConnection");
    if (!Check(
            client.Connected(),
            "connect offloaded exception RPC client")) {
        return false;
    }

    const auto channel = client.Channel();
    CallOptions call_options;
    call_options.timeout = std::chrono::seconds{10};
    const RpcResult probe = te::coro::SyncWait(
        channel->Call(
            kFastInlineMethod,
            "probe",
            call_options));
    const RpcResult runtime_error = te::coro::SyncWait(
        channel->Call(
            kOffloadRuntimeErrorMethod,
            "runtime",
            call_options));
    const RpcResult unknown_exception = te::coro::SyncWait(
        channel->Call(
            kOffloadUnknownExceptionMethod,
            "unknown",
            call_options));
    const RpcResult healthy = te::coro::SyncWait(
        channel->Call(
            kFastInlineMethod,
            "still healthy",
            call_options));
    const bool tasks_drained = WaitUntil(
        [&server = fixture.Server()]() {
            return server.ActiveTaskCount() == 0;
        },
        std::chrono::seconds{10});

    std::thread::id local_io_thread{};
    std::thread::id local_worker_thread{};
    {
        const std::lock_guard lock(state_mu);
        local_io_thread = io_thread;
        local_worker_thread = worker_thread;
    }

    client.Close();
    client_executor.Invalidate();

    return Check(
               probe.status == RpcStatus::kOk,
               "initial inline probe failed") &&
           Check(
               runtime_error.status ==
                   RpcStatus::kInternalError,
               "offloaded std exception was not isolated") &&
           Check(
               unknown_exception.status ==
                   RpcStatus::kInternalError,
               "offloaded unknown exception was not isolated") &&
           Check(
               healthy.status == RpcStatus::kOk &&
                   healthy.payload == "still healthy",
               "server was unhealthy after offloaded exceptions") &&
           Check(
               local_worker_thread != std::thread::id{} &&
                   local_worker_thread != local_io_thread,
               "throwing handlers did not run on a worker") &&
           Check(tasks_drained, "throwing offload task did not drain");
}

bool TestStoppedWorkerPoolFailsOffload() {
    TestDeadline deadline{"stopped worker pool offload"};
    te::coro::ThreadPoolExecutor stopped_pool{1};
    stopped_pool.Stop();

    std::atomic<bool> offloaded_handler_called{false};
    const MethodHandler offloaded_handler =
        [&](std::string payload) -> te::coro::Task<RpcResult> {
        offloaded_handler_called.store(
            true,
            std::memory_order_release);
        co_return RpcResult{
            RpcStatus::kOk,
            std::move(payload)};
    };
    const MethodHandler inline_handler =
        [](std::string payload) -> te::coro::Task<RpcResult> {
        co_return RpcResult{
            RpcStatus::kOk,
            std::move(payload)};
    };

    RpcServerOptions options;
    options.worker_pool = &stopped_pool;
    bool configured = true;
    ServerFixture fixture(
        options,
        [&configured,
         &offloaded_handler,
         &inline_handler](RpcServer& server) {
            configured =
                server.RegisterMethod(
                    kStoppedPoolMethod,
                    offloaded_handler,
                    te::rpc::MethodOptions{
                        .offload_to_worker = true}) &&
                server.RegisterMethod(
                    kFastInlineMethod,
                    inline_handler);
        });
    if (!Check(configured, "register stopped-pool methods") ||
        !Check(fixture.Healthy(), "start stopped-pool server")) {
        return false;
    }

    te::net::EventLoopThread client_thread(
        nullptr,
        "RpcServerStoppedPoolClient");
    te::net::EventLoop* client_loop =
        client_thread.StartLoop();
    te::rpc::EventLoopExecutor client_executor(client_loop);
    LoopbackClient client(
        client_loop,
        client_executor,
        fixture.Port(),
        "RpcServerStoppedPoolConnection");
    if (!Check(
            client.Connected(),
            "connect stopped-pool RPC client")) {
        return false;
    }

    CallOptions call_options;
    call_options.timeout = std::chrono::seconds{10};
    const RpcResult rejected = te::coro::SyncWait(
        client.Channel()->Call(
            kStoppedPoolMethod,
            "reject",
            call_options));
    const RpcResult healthy = te::coro::SyncWait(
        client.Channel()->Call(
            kFastInlineMethod,
            "healthy",
            call_options));
    const bool tasks_drained = WaitUntil(
        [&server = fixture.Server()]() {
            return server.ActiveTaskCount() == 0;
        },
        std::chrono::seconds{10});

    client.Close();
    client_executor.Invalidate();

    return Check(
               rejected.status == RpcStatus::kInternalError,
               "stopped worker pool did not fail the offload") &&
           Check(
               !offloaded_handler_called.load(
                   std::memory_order_acquire),
               "handler ran despite the stopped worker pool") &&
           Check(
               healthy.status == RpcStatus::kOk &&
                   healthy.payload == "healthy",
               "server was unhealthy after a failed offload") &&
           Check(
               tasks_drained,
               "stopped-pool offload task did not drain");
}

bool TestExternalWorkerPoolIsBorrowed() {
    TestDeadline deadline{"external worker pool ownership"};
    te::coro::ThreadPoolExecutor external_pool{1};

    std::mutex state_mu;
    std::condition_variable state_cv;
    bool first_probe_finished = false;
    bool second_probe_finished = false;
    std::thread::id pool_thread{};
    external_pool.Post([&]() {
        {
            const std::lock_guard lock(state_mu);
            pool_thread = std::this_thread::get_id();
            first_probe_finished = true;
            state_cv.notify_all();
        }
    });

    RpcServerOptions options;
    options.worker_pool = &external_pool;
    options.worker_threads = 2;
    std::thread::id handler_thread{};
    const MethodHandler handler =
        [&](std::string payload) -> te::coro::Task<RpcResult> {
        {
            const std::lock_guard lock(state_mu);
            handler_thread = std::this_thread::get_id();
        }
        co_return RpcResult{
            RpcStatus::kOk,
            std::move(payload)};
    };
    bool configured = true;
    ServerFixture fixture(
        options,
        [&configured, &handler](RpcServer& server) {
            configured = server.RegisterMethod(
                kExternalPoolMethod,
                handler,
                te::rpc::MethodOptions{
                    .offload_to_worker = true});
        });
    if (!Check(configured, "register external pool method") ||
        !Check(fixture.Healthy(), "start external pool server")) {
        return false;
    }

    RpcResult result{
        RpcStatus::kConnectionClosed,
        {}};
    {
        te::net::EventLoopThread client_thread(
            nullptr,
            "RpcServerExternalPoolClient");
        te::net::EventLoop* client_loop =
            client_thread.StartLoop();
        te::rpc::EventLoopExecutor client_executor(client_loop);
        LoopbackClient client(
            client_loop,
            client_executor,
            fixture.Port(),
            "RpcServerExternalPoolConnection");
        if (!Check(
                client.Connected(),
                "connect external pool RPC client")) {
            return false;
        }

        CallOptions call_options;
        call_options.timeout = std::chrono::seconds{10};
        result = te::coro::SyncWait(
            client.Channel()->Call(
                kExternalPoolMethod,
                "borrowed",
                call_options));
        client.Close();
        client_executor.Invalidate();
    }

    fixture.Server().Stop();
    bool accepted_after_stop = false;
    try {
        external_pool.Post([&]() {
            {
                const std::lock_guard lock(state_mu);
                second_probe_finished = true;
                state_cv.notify_all();
            }
        });
        accepted_after_stop = true;
    } catch (...) {
    }
    const bool pool_usable_after_stop = WaitUntil(
        [&state_mu, &state_cv, &second_probe_finished]() {
            std::unique_lock lock(state_mu);
            return state_cv.wait_for(
                lock,
                std::chrono::milliseconds{1},
                [&second_probe_finished]() {
                    return second_probe_finished;
                });
        },
        std::chrono::seconds{10});
    const bool first_pool_probe_finished =
        WaitUntil(
            [&state_mu, &first_probe_finished]() {
                const std::lock_guard lock(state_mu);
                return first_probe_finished;
            },
            std::chrono::seconds{10});

    std::thread::id local_pool_thread{};
    std::thread::id local_handler_thread{};
    {
        const std::lock_guard lock(state_mu);
        local_pool_thread = pool_thread;
        local_handler_thread = handler_thread;
    }

    return Check(
               first_pool_probe_finished &&
                   local_pool_thread != std::thread::id{},
               "external pool probe did not run") &&
           Check(
               result.status == RpcStatus::kOk &&
                   result.payload == "borrowed",
               "external pool RPC failed") &&
           Check(
               local_handler_thread == local_pool_thread,
               "handler did not run on the external pool") &&
           Check(
               accepted_after_stop && pool_usable_after_stop,
               "server.Stop() stopped the caller-owned pool");
}

bool TestExternalWorkerPoolDrainsOnStop() {
    TestDeadline deadline{"external pool drain on server stop"};
    te::coro::ThreadPoolExecutor external_pool{1};

    std::mutex handler_mu;
    std::condition_variable handler_cv;
    bool handler_started = false;
    bool finish_requested = false;
    bool handler_finished = false;
    const MethodHandler handler =
        [&](std::string payload) -> te::coro::Task<RpcResult> {
        std::unique_lock lock(handler_mu);
        handler_started = true;
        handler_cv.notify_all();
        handler_cv.wait(lock, [&finish_requested]() {
            return finish_requested;
        });
        handler_finished = true;
        lock.unlock();
        co_return RpcResult{
            RpcStatus::kOk,
            std::move(payload)};
    };

    RpcServerOptions options;
    options.worker_pool = &external_pool;
    bool configured = true;
    ServerFixture fixture(
        options,
        [&configured, &handler](RpcServer& server) {
            configured = server.RegisterMethod(
                kLoopStopOffloadMethod,
                handler,
                te::rpc::MethodOptions{
                    .offload_to_worker = true});
        });
    if (!Check(
            configured,
            "register external-pool drain method") ||
        !Check(
            fixture.Healthy(),
            "start external-pool drain server")) {
        return false;
    }

    te::net::EventLoopThread client_thread(
        nullptr,
        "RpcServerExternalDrainClient");
    te::net::EventLoop* client_loop =
        client_thread.StartLoop();
    te::rpc::EventLoopExecutor client_executor(client_loop);
    LoopbackClient client(
        client_loop,
        client_executor,
        fixture.Port(),
        "RpcServerExternalDrainConnection");
    if (!Check(
            client.Connected(),
            "connect external-pool drain client")) {
        return false;
    }

    const auto channel = client.Channel();
    CallOptions call_options;
    call_options.timeout = std::chrono::seconds{20};
    bool call_returned = false;
    std::thread caller([&]() {
        try {
            (void)te::coro::SyncWait(
                channel->Call(
                    kLoopStopOffloadMethod,
                    "drain",
                    call_options));
        } catch (...) {
        }
        call_returned = true;
    });

    const bool started = WaitUntil(
        [&handler_mu, &handler_cv, &handler_started]() {
            std::unique_lock lock(handler_mu);
            return handler_cv.wait_for(
                lock,
                std::chrono::milliseconds{1},
                [&handler_started]() {
                    return handler_started;
                });
        },
        std::chrono::seconds{10});

    std::atomic<bool> stop_invoked{false};
    std::atomic<bool> stop_completed{false};
    std::atomic<bool> stop_called_outside_loop{false};
    std::thread stopper([&]() {
        stop_called_outside_loop.store(
            !fixture.BaseLoop()->IsInLoopThread(),
            std::memory_order_release);
        stop_invoked.store(true, std::memory_order_release);
        fixture.Server().Stop();
        stop_completed.store(true, std::memory_order_release);
    });

    const bool stop_started = WaitUntil(
        [&stop_invoked]() {
            return stop_invoked.load(std::memory_order_acquire);
        },
        std::chrono::seconds{10});
    std::this_thread::sleep_for(std::chrono::milliseconds{20});
    {
        const std::lock_guard lock(handler_mu);
        finish_requested = true;
        handler_cv.notify_all();
    }

    stopper.join();
    caller.join();

    std::atomic<bool> second_probe_finished{false};
    bool accepted_after_stop = false;
    try {
        external_pool.Post([&]() {
            second_probe_finished.store(
                true,
                std::memory_order_release);
        });
        accepted_after_stop = true;
    } catch (...) {
    }
    const bool pool_usable_after_stop = accepted_after_stop &&
        WaitUntil(
            [&second_probe_finished]() {
                return second_probe_finished.load(
                    std::memory_order_acquire);
            },
            std::chrono::seconds{10});

    bool local_handler_finished = false;
    {
        const std::lock_guard lock(handler_mu);
        local_handler_finished = handler_finished;
    }
    const bool active_tasks_drained =
        fixture.Server().ActiveTaskCount() == 0;

    client.Close();
    client_executor.Invalidate();

    return Check(started, "external-pool drain handler did not start") &&
           Check(
               stop_started &&
                   stop_called_outside_loop.load(
                       std::memory_order_acquire),
               "server.Stop() was not called outside the loop thread") &&
           Check(
               local_handler_finished,
               "external-pool handler did not finish during Stop()") &&
           Check(
               stop_completed.load(std::memory_order_acquire),
               "server.Stop() did not complete external-pool drain") &&
           Check(
               call_returned,
               "external-pool RPC did not finish during Stop()") &&
           Check(
               active_tasks_drained,
               "external-pool offload task remained active") &&
           Check(
               pool_usable_after_stop,
               "server.Stop() stopped the caller-owned pool");
}

bool TestLoopStopWhileOffloadedHandlerRuns() {
    TestDeadline deadline{"loop stop during offloaded handler"};
    RpcServerOptions options;
    options.worker_threads = 1;

    std::mutex handler_mu;
    std::condition_variable handler_cv;
    bool handler_started = false;
    bool finish_requested = false;
    bool handler_finished = false;
    const MethodHandler handler =
        [&](std::string payload) -> te::coro::Task<RpcResult> {
        std::unique_lock lock(handler_mu);
        handler_started = true;
        handler_cv.notify_all();
        handler_cv.wait(lock, [&finish_requested]() {
            return finish_requested;
        });
        handler_finished = true;
        lock.unlock();
        co_return RpcResult{
            RpcStatus::kOk,
            std::move(payload)};
    };

    bool configured = true;
    ServerFixture fixture(
        options,
        [&configured, &handler](RpcServer& server) {
            configured = server.RegisterMethod(
                kLoopStopOffloadMethod,
                handler,
                te::rpc::MethodOptions{
                    .offload_to_worker = true});
        });
    if (!Check(configured, "register loop-stop method") ||
        !Check(fixture.Healthy(), "start loop-stop server")) {
        return false;
    }

    te::net::EventLoopThread client_thread(
        nullptr,
        "RpcServerLoopStopClient");
    te::net::EventLoop* client_loop =
        client_thread.StartLoop();
    te::rpc::EventLoopExecutor client_executor(client_loop);
    LoopbackClient client(
        client_loop,
        client_executor,
        fixture.Port(),
        "RpcServerLoopStopConnection");
    if (!Check(client.Connected(), "connect loop-stop RPC client")) {
        return false;
    }

    const auto channel = client.Channel();
    CallOptions call_options;
    call_options.timeout = std::chrono::seconds{20};
    bool call_returned = false;
    std::thread caller([&]() {
        try {
            (void)te::coro::SyncWait(
                channel->Call(
                    kLoopStopOffloadMethod,
                    "stop race",
                    call_options));
        } catch (...) {
        }
        call_returned = true;
    });

    const bool started = WaitUntil(
        [&handler_mu, &handler_cv, &handler_started]() {
            std::unique_lock lock(handler_mu);
            return handler_cv.wait_for(
                lock,
                std::chrono::milliseconds{1},
                [&handler_started]() {
                    return handler_started;
                });
        },
        std::chrono::seconds{10});

    std::atomic<bool> stop_invoked{false};
    std::atomic<bool> stop_completed{false};
    std::atomic<bool> stop_called_outside_loop{false};
    std::thread stopper([&]() {
        stop_called_outside_loop.store(
            !fixture.BaseLoop()->IsInLoopThread(),
            std::memory_order_release);
        stop_invoked.store(true, std::memory_order_release);
        fixture.Server().Stop();
        stop_completed.store(true, std::memory_order_release);
    });

    const bool stop_started = WaitUntil(
        [&stop_invoked]() {
            return stop_invoked.load(std::memory_order_acquire);
        },
        std::chrono::seconds{10});
    {
        const std::lock_guard lock(handler_mu);
        finish_requested = true;
        handler_cv.notify_all();
    }

    stopper.join();
    caller.join();
    const bool server_disconnected = WaitUntil(
        [&client]() { return client.Channel() == nullptr; },
        std::chrono::seconds{10});

    bool local_handler_finished = false;
    {
        const std::lock_guard lock(handler_mu);
        local_handler_finished = handler_finished;
    }
    const bool local_stop_completed =
        stop_completed.load(std::memory_order_acquire);
    const bool active_tasks_drained =
        fixture.Server().ActiveTaskCount() == 0;

    client.Close();
    client_executor.Invalidate();

    return Check(started, "offloaded stop-race handler did not start") &&
           Check(
               stop_started &&
                   stop_called_outside_loop.load(
                       std::memory_order_acquire),
               "server.Stop() was not called outside the loop thread") &&
           Check(
               server_disconnected,
               "server.Stop() did not invalidate/close the IO loop path") &&
           Check(
               local_handler_finished,
               "offloaded handler did not finish after loop stop") &&
           Check(
               local_stop_completed,
               "server.Stop() hung while switching back to a dead loop") &&
           Check(
               call_returned,
               "blocked RPC did not finish after loop stop") &&
           Check(
               active_tasks_drained,
               "loop-stop offload task remained active");
}

bool TestMultiIoThreadStress() {
    TestDeadline deadline{"multi-IO-thread stress"};
    RpcServerOptions options;
    options.io_threads = 4;
    options.name = "RpcServerStress";
    bool configured = true;
    ServerFixture fixture(
        options,
        [&configured](RpcServer& server) {
            configured =
                server.RegisterMethod(
                    kEchoMethod,
                    EchoHandler()) &&
                server.RegisterMethod(
                    kRuntimeErrorMethod,
                    RuntimeErrorHandler());
        });
    if (!Check(configured, "register stress methods") ||
        !Check(fixture.Healthy(), "start multi-thread server")) {
        return false;
    }

    RpcServer& server = fixture.Server();

    te::net::EventLoopThread client_thread(
        nullptr,
        "RpcServerStressClient");
    te::net::EventLoop* client_loop = client_thread.StartLoop();
    te::rpc::EventLoopExecutor client_executor(client_loop);
    std::vector<std::unique_ptr<LoopbackClient>> clients;
    clients.reserve(4);
    for (std::size_t index = 0; index < 4; ++index) {
        clients.emplace_back(std::make_unique<LoopbackClient>(
            client_loop,
            client_executor,
            fixture.Port(),
            "RpcServerStressClient-" +
                std::to_string(index)));
        if (!Check(
                clients.back()->Connected(),
                "connect stress RPC client")) {
            return false;
        }
    }

    constexpr std::size_t kCallerCount = 8;
    constexpr std::size_t kCallsPerCaller = 50;
    std::atomic<std::size_t> ready{0};
    std::atomic<bool> release{false};
    std::atomic<std::size_t> failures{0};
    std::vector<std::jthread> callers;
    callers.reserve(kCallerCount);
    for (std::size_t caller = 0;
         caller < kCallerCount;
         ++caller) {
        callers.emplace_back([&, caller]() {
            ready.fetch_add(1, std::memory_order_release);
            while (!release.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }

            const auto channel =
                clients[caller % clients.size()]->Channel();
            for (std::size_t call = 0;
                 call < kCallsPerCaller;
                 ++call) {
                const std::size_t kind = call % 5;
                CallOptions call_options;
                call_options.timeout = std::chrono::seconds{20};
                call_options.enable_crc32c =
                    ((caller + call) & 1U) == 0;

                try {
                    if (kind == 0 || kind == 1 || kind == 2) {
                        const std::string payload =
                            std::to_string(caller) + ":" +
                            std::to_string(call);
                        const RpcResult result =
                            te::coro::SyncWait(
                                channel->Call(
                                    kEchoMethod,
                                    payload,
                                    call_options));
                        if (result.status != RpcStatus::kOk ||
                            result.payload != payload) {
                            failures.fetch_add(
                                1,
                                std::memory_order_relaxed);
                        }
                    } else if (kind == 3) {
                        const RpcResult result =
                            te::coro::SyncWait(
                                channel->Call(
                                    kUnknownMethod,
                                    {},
                                    call_options));
                        if (result.status !=
                            RpcStatus::kMethodNotFound) {
                            failures.fetch_add(
                                1,
                                std::memory_order_relaxed);
                        }
                    } else {
                        const RpcResult result =
                            te::coro::SyncWait(
                                channel->Call(
                                    kRuntimeErrorMethod,
                                    {},
                                    call_options));
                        if (result.status !=
                            RpcStatus::kInternalError) {
                            failures.fetch_add(
                                1,
                                std::memory_order_relaxed);
                        }
                    }
                } catch (...) {
                    failures.fetch_add(
                        1,
                        std::memory_order_relaxed);
                }
            }
        });
    }

    while (ready.load(std::memory_order_acquire) != kCallerCount) {
        std::this_thread::yield();
    }
    release.store(true, std::memory_order_release);
    for (auto& caller : callers) {
        caller.join();
    }

    const bool tasks_drained = WaitUntil(
        [&server]() { return server.ActiveTaskCount() == 0; },
        std::chrono::seconds{10});
    clients.clear();
    client_executor.Invalidate();

    return Check(
               failures.load(std::memory_order_relaxed) == 0,
               "stress calls returned unexpected outcomes") &&
           Check(
               tasks_drained,
               "stress left active tasks behind");
}

}  // namespace

int main() {
    const std::vector<
        std::pair<const char*, std::function<bool()>>> tests{
        {"RegistrationAndLifecycle", TestRegistrationAndLifecycle},
        {"StartFailureCanRetry", TestStartFailureCanRetry},
        {"UnknownMethodAndExceptionIsolation",
         TestUnknownMethodAndExceptionIsolation},
        {"AsyncExceptionIsolation",
         TestAsyncExceptionIsolation},
        {"OffloadedSlowRpcDoesNotBlockSameLoop",
         TestOffloadedSlowRpcDoesNotBlockSameLoop},
        {"OffloadedExceptionsAreIsolated",
         TestOffloadedExceptionsAreIsolated},
        {"StoppedWorkerPoolFailsOffload",
         TestStoppedWorkerPoolFailsOffload},
        {"ExternalWorkerPoolIsBorrowed",
         TestExternalWorkerPoolIsBorrowed},
        {"ExternalWorkerPoolDrainsOnStop",
         TestExternalWorkerPoolDrainsOnStop},
        {"LoopStopWhileOffloadedHandlerRuns",
         TestLoopStopWhileOffloadedHandlerRuns},
        {"MultiIoThreadStress", TestMultiIoThreadStress},
    };

    for (const auto& [name, test] : tests) {
        if (!test()) {
            std::fprintf(
                stderr,
                "rpc_server_test case failed: %s\n",
                name);
            return 1;
        }
    }
    std::puts("rpc_server_test passed");
    return 0;
}
