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
          server_(std::make_unique<RpcServer>(
              thread_.StartLoop(),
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

private:
    te::net::EventLoopThread thread_;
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
