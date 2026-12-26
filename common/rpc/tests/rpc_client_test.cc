#include "te/rpc/rpc_client.h"

#include "te/coro/async_scope.h"
#include "te/coro/sync_wait.h"
#include "te/coro/task.h"
#include "te/net/event_loop.h"
#include "te/net/event_loop_thread.h"
#include "te/net/inet_address.h"
#include "te/rpc/event_loop_executor.h"
#include "te/rpc/rpc_server.h"
#include "te/rpc/types.h"

#include <atomic>
#include <barrier>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;
using te::rpc::CallOptions;
using te::rpc::MethodHandler;
using te::rpc::RpcClient;
using te::rpc::RpcClientOptions;
using te::rpc::RpcResult;
using te::rpc::RpcServer;
using te::rpc::RpcServerOptions;
using te::rpc::RpcStatus;

constexpr std::uint32_t kEchoMethod = 1;
constexpr std::uint32_t kBlockMethod = 2;

bool Check(bool condition, const char* message) {
    if (!condition) {
        std::fprintf(
            stderr,
            "rpc_client_test failed: %s\n",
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
                      "rpc_client_test timed out: %s\n",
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
        std::this_thread::sleep_for(std::chrono::milliseconds{2});
    }
    return true;
}

MethodHandler EchoHandler() {
    return [](std::string payload) -> te::coro::Task<RpcResult> {
        co_return RpcResult{
            RpcStatus::kOk,
            std::move(payload)};
    };
}

class TestServer {
public:
    explicit TestServer(const char* name)
        : thread_(nullptr, name),
          loop_(thread_.StartLoop()) {}

    ~TestServer() {
        Stop();
    }

    TestServer(const TestServer&) = delete;
    TestServer& operator=(const TestServer&) = delete;

    bool Start(
        std::uint16_t port,
        RpcServerOptions options,
        std::function<void(RpcServer&)> configure) {
        Stop();
        server_ = std::make_unique<RpcServer>(
            loop_,
            te::net::InetAddress(port, true, false),
            std::move(options));
        configure(*server_);
        int saved_errno = 0;
        if (!server_->Start(&saved_errno)) {
            server_.reset();
            return false;
        }
        port_ = server_->LocalAddress().Port();
        return true;
    }

    void Stop() noexcept {
        if (!server_) {
            return;
        }
        server_->Stop();
        server_.reset();
    }

    [[nodiscard]] std::uint16_t Port() const noexcept {
        return port_;
    }

    [[nodiscard]] te::net::EventLoop* Loop() const noexcept {
        return loop_;
    }

    [[nodiscard]] RpcServer& Server() noexcept {
        return *server_;
    }

private:
    te::net::EventLoopThread thread_;
    te::net::EventLoop* loop_;
    std::unique_ptr<RpcServer> server_;
    std::uint16_t port_{0};
};

class ResultBox {
public:
    void Set(RpcResult result) noexcept {
        {
            const std::lock_guard lock(mu_);
            result_ = std::move(result);
            ready_ = true;
        }
        cv_.notify_one();
    }

    [[nodiscard]] RpcResult Wait() {
        std::unique_lock lock(mu_);
        cv_.wait(lock, [this]() { return ready_; });
        return std::move(*result_);
    }

private:
    std::mutex mu_;
    std::condition_variable cv_;
    std::optional<RpcResult> result_;
    bool ready_{false};
};

bool TestLazyConnectAndBasicCall() {
    TestDeadline deadline{"lazy connect and basic call"};
    RpcServerOptions server_options;
    server_options.idle_timeout = std::chrono::milliseconds{200};
    TestServer server("RpcClientBasicServer");
    if (!Check(
            server.Start(
                0,
                server_options,
                [](RpcServer& rpc_server) {
                    (void)rpc_server.RegisterMethod(
                        kEchoMethod,
                        EchoHandler());
                }),
            "start basic RPC server")) {
        return false;
    }

    te::net::EventLoopThread client_thread(
        nullptr,
        "RpcClientBasicLoop");
    te::net::EventLoop* client_loop = client_thread.StartLoop();
    RpcClientOptions options;
    options.name = "basic-client";
    options.heartbeat_interval = std::chrono::milliseconds{20};
    RpcClient client(
        client_loop,
        te::net::InetAddress("127.0.0.1", server.Port(), false),
        std::move(options));

    std::this_thread::sleep_for(std::chrono::milliseconds{50});
    if (!Check(
            server.Server().ActiveConnectionCount() == 0,
            "RpcClient connected before first call")) {
        return false;
    }

    CallOptions call_options;
    call_options.timeout = std::chrono::seconds{5};
    const RpcResult first = te::coro::SyncWait(
        client.Call(kEchoMethod, "lazy", call_options));
    if (!Check(
            first.status == RpcStatus::kOk &&
                first.payload == "lazy",
            "lazy call did not reach the server")) {
        return false;
    }

    const std::chrono::milliseconds immediate_timeouts[] = {
        std::chrono::milliseconds{0},
        std::chrono::milliseconds{-1}};
    for (const auto timeout : immediate_timeouts) {
        CallOptions immediate_options;
        immediate_options.timeout = timeout;
        const auto start = Clock::now();
        const RpcResult immediate = te::coro::SyncWait(
            client.Call(
                kEchoMethod,
                "immediate-timeout",
                immediate_options));
        if (!Check(
                immediate.status == RpcStatus::kTimeout &&
                    Clock::now() - start < std::chrono::seconds{1},
                "non-positive timeout did not return kTimeout immediately")) {
            return false;
        }
    }

    te::coro::AsyncScope scope;
    ResultBox loop_result;
    const bool queued = client_thread.QueueIfRunning(
        [&client, &scope, &loop_result]() {
            scope.Spawn(
                [](RpcClient& rpc_client, ResultBox& result) ->
                    te::coro::Task<void> {
                    CallOptions options;
                    options.timeout = std::chrono::seconds{5};
                    result.Set(co_await rpc_client.Call(
                        kEchoMethod,
                        "on-loop",
                        options));
                    co_return;
                }(client, loop_result));
        });
    if (!Check(queued, "queue call on the client loop")) {
        return false;
    }
    const RpcResult on_loop = loop_result.Wait();
    te::coro::SyncWait(scope.Join());
    if (!Check(
            on_loop.status == RpcStatus::kOk &&
                on_loop.payload == "on-loop",
            "call invoked on the loop thread failed")) {
        return false;
    }

    std::this_thread::sleep_for(std::chrono::milliseconds{250});
    const RpcResult after_heartbeats = te::coro::SyncWait(
        client.Call(kEchoMethod, "heartbeat", call_options));
    if (!Check(
            after_heartbeats.status == RpcStatus::kOk &&
                after_heartbeats.payload == "heartbeat",
            "heartbeats did not keep an idle connection usable")) {
        return false;
    }

    RpcClient explicit_client(
        client_loop,
        te::net::InetAddress("127.0.0.1", server.Port(), false));
    explicit_client.Connect();
    if (!Check(
            WaitUntil(
                [&server]() {
                    return server.Server().ActiveConnectionCount() >= 2;
                },
                std::chrono::seconds{5}),
            "explicit Connect did not establish a connection") ||
        !Check(
            te::coro::SyncWait(
                explicit_client.Call(
                    kEchoMethod,
                    "explicit",
                    call_options))
                    .status == RpcStatus::kOk,
            "call on explicitly connected client failed")) {
        return false;
    }
    explicit_client.Stop();

    client.Stop();
    return true;
}

bool TestAutomaticReconnectAfterServerRestart() {
    TestDeadline deadline{"automatic reconnect after restart"};
    TestServer server("RpcClientRestartServer");
    auto configure = [](RpcServer& rpc_server) {
        (void)rpc_server.RegisterMethod(
            kEchoMethod,
            EchoHandler());
    };
    if (!Check(
            server.Start(0, {}, configure),
            "start initial reconnect server")) {
        return false;
    }
    const std::uint16_t port = server.Port();

    te::net::EventLoopThread client_thread(
        nullptr,
        "RpcClientRestartLoop");
    RpcClient client(
        client_thread.StartLoop(),
        te::net::InetAddress("127.0.0.1", port, false));
    CallOptions call_options;
    call_options.timeout = std::chrono::seconds{10};
    if (!Check(
            te::coro::SyncWait(
                client.Call(kEchoMethod, "before", call_options))
                    .status == RpcStatus::kOk,
            "initial call before server restart failed")) {
        return false;
    }

    server.Stop();
    std::this_thread::sleep_for(std::chrono::milliseconds{50});
    if (!Check(
            server.Start(port, {}, configure),
            "restart server on the same port")) {
        return false;
    }
    if (!Check(
            WaitUntil(
                [&server]() {
                    return server.Server().ActiveConnectionCount() != 0;
                },
                std::chrono::seconds{10}),
            "TcpClient retry did not reconnect automatically")) {
        return false;
    }

    const RpcResult result = te::coro::SyncWait(
        client.Call(kEchoMethod, "after", call_options));
    if (!Check(
            result.status == RpcStatus::kOk &&
                result.payload == "after",
            "call after automatic reconnect failed")) {
        return false;
    }
    client.Stop();
    return true;
}

bool TestDownServerTimeoutAndCancellation() {
    TestDeadline deadline{"down server timeout and cancellation"};
    TestServer port_server("RpcClientUnusedPortServer");
    if (!Check(
            port_server.Start(
                0,
                {},
                [](RpcServer&) {}),
            "reserve a loopback port")) {
        return false;
    }
    const std::uint16_t unused_port = port_server.Port();
    port_server.Stop();

    te::net::EventLoopThread client_thread(
        nullptr,
        "RpcClientDownLoop");
    RpcClient client(
        client_thread.StartLoop(),
        te::net::InetAddress("127.0.0.1", unused_port, false));

    std::stop_source pre_cancel_source;
    pre_cancel_source.request_stop();
    CallOptions pre_cancel_options;
    pre_cancel_options.timeout = std::chrono::seconds{10};
    pre_cancel_options.stop_token = pre_cancel_source.get_token();
    const auto pre_cancel_start = Clock::now();
    const RpcResult pre_cancelled = te::coro::SyncWait(
        client.Call(
            kEchoMethod,
            "pre-cancelled",
            pre_cancel_options));
    if (!Check(
            pre_cancelled.status == RpcStatus::kCancelled &&
                Clock::now() - pre_cancel_start <
                    std::chrono::seconds{1},
            "pre-cancelled call did not return kCancelled immediately")) {
        return false;
    }

    CallOptions timeout_options;
    timeout_options.timeout = std::chrono::milliseconds{80};
    const auto timeout_start = Clock::now();
    const RpcResult timed_out = te::coro::SyncWait(
        client.Call(kEchoMethod, "timeout", timeout_options));
    const auto timeout_elapsed = Clock::now() - timeout_start;
    if (!Check(
            timed_out.status == RpcStatus::kTimeout,
            "call while server is down did not time out") ||
        !Check(
            timeout_elapsed < std::chrono::seconds{2},
            "down-server timeout took too long")) {
        return false;
    }

    std::stop_source cancel_source;
    CallOptions cancel_options;
    cancel_options.timeout = std::chrono::seconds{10};
    cancel_options.stop_token = cancel_source.get_token();
    ResultBox cancelled_result;
    std::jthread caller([&client, &cancel_options, &cancelled_result]() {
        cancelled_result.Set(te::coro::SyncWait(
            client.Call(kEchoMethod, "cancel", cancel_options)));
    });
    std::this_thread::sleep_for(std::chrono::milliseconds{40});
    cancel_source.request_stop();
    const RpcResult cancelled = cancelled_result.Wait();
    caller.join();
    if (!Check(
            cancelled.status == RpcStatus::kCancelled,
            "stop_token did not cancel a connection wait")) {
        return false;
    }

    client.Stop();
    return true;
}

bool TestStopDuringConnectAndInflightCall() {
    TestDeadline deadline{"stop during connect and in-flight call"};

    TestServer port_server("RpcClientStopPortServer");
    if (!Check(
            port_server.Start(
                0,
                {},
                [](RpcServer&) {}),
            "reserve a port for connect cancellation")) {
        return false;
    }
    const std::uint16_t unused_port = port_server.Port();
    port_server.Stop();

    te::net::EventLoopThread connect_thread(
        nullptr,
        "RpcClientStopConnectLoop");
    RpcClient connecting_client(
        connect_thread.StartLoop(),
        te::net::InetAddress("127.0.0.1", unused_port, false));
    CallOptions long_options;
    long_options.timeout = std::chrono::seconds{10};
    ResultBox connect_result;
    std::atomic<bool> connect_started{false};
    std::jthread connect_caller(
        [&connecting_client,
         &connect_result,
         &connect_started,
         options = long_options]() {
            connect_started.store(true, std::memory_order_release);
            connect_result.Set(te::coro::SyncWait(
                connecting_client.Call(
                    kEchoMethod,
                    "stop-connect",
                    options)));
        });
    if (!Check(
            WaitUntil(
                [&connect_started]() {
                    return connect_started.load(
                        std::memory_order_acquire);
                },
                std::chrono::seconds{2}),
            "connect cancellation caller did not start")) {
        return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds{80});
    connecting_client.Stop();
    const RpcResult connect_stopped = connect_result.Wait();
    connect_caller.join();
    if (!Check(
            connect_stopped.status == RpcStatus::kLoopStopped,
            "Stop did not cancel a connection attempt")) {
        return false;
    }

    std::atomic<bool> handler_entered{false};
    auto blocked_handler =
        [entered = &handler_entered](
            std::string payload) -> te::coro::Task<RpcResult> {
        entered->store(true, std::memory_order_release);
        std::this_thread::sleep_for(std::chrono::milliseconds{400});
        co_return RpcResult{
            RpcStatus::kOk,
            std::move(payload)};
    };
    TestServer server("RpcClientInflightServer");
    if (!Check(
            server.Start(
                0,
                {},
                [&blocked_handler](RpcServer& rpc_server) {
                    (void)rpc_server.RegisterMethod(
                        kBlockMethod,
                        blocked_handler);
                }),
            "start in-flight stop server")) {
        return false;
    }

    te::net::EventLoopThread call_thread(
        nullptr,
        "RpcClientStopCallLoop");
    RpcClient called_client(
        call_thread.StartLoop(),
        te::net::InetAddress("127.0.0.1", server.Port(), false));
    ResultBox inflight_result;
    std::jthread call_caller(
        [&called_client, &inflight_result, options = long_options]() {
            inflight_result.Set(te::coro::SyncWait(
                called_client.Call(
                    kBlockMethod,
                    "stop-inflight",
                    options)));
        });
    if (!Check(
            WaitUntil(
                [&handler_entered]() {
                    return handler_entered.load(
                        std::memory_order_acquire);
                },
                std::chrono::seconds{10}),
            "in-flight request did not reach the server")) {
        return false;
    }

    called_client.Stop();
    called_client.Stop();
    const RpcResult inflight_stopped = inflight_result.Wait();
    call_caller.join();
    if (!Check(
            inflight_stopped.status == RpcStatus::kConnectionClosed,
            "Stop did not cancel an in-flight RPC call")) {
        return false;
    }

    const RpcResult after_stop = te::coro::SyncWait(
        called_client.Call(kEchoMethod, "closed", long_options));
    if (!Check(
            after_stop.status == RpcStatus::kLoopStopped,
            "Stop was not terminal")) {
        return false;
    }

    called_client.Connect();
    const RpcResult after_connect = te::coro::SyncWait(
        called_client.Call(kEchoMethod, "still-closed", long_options));
    return Check(
        after_connect.status == RpcStatus::kLoopStopped,
        "Connect restarted a stopped RpcClient");
}

bool TestDisabledRetryAfterDisconnect() {
    TestDeadline deadline{"disabled retry after disconnect"};
    std::optional<te::rpc::EventLoopExecutor> server_executor;
    TestServer server("RpcClientNoRetryServer");
    server_executor.emplace(server.Loop());
    std::atomic<bool> handler_finished{false};
    auto blocked_handler =
        [&server_executor, &handler_finished](
            std::string payload) -> te::coro::Task<RpcResult> {
        co_await te::rpc::AsyncSleep(
            *server_executor,
            std::chrono::seconds{2});
        handler_finished.store(true, std::memory_order_release);
        co_return RpcResult{RpcStatus::kOk, std::move(payload)};
    };
    RpcServerOptions server_options;
    server_options.idle_timeout = std::chrono::milliseconds{200};
    if (!Check(
            server.Start(
                0,
                std::move(server_options),
                [&blocked_handler](RpcServer& rpc_server) {
                    (void)rpc_server.RegisterMethod(
                        kBlockMethod,
                        blocked_handler);
                }),
            "start no-retry RPC server")) {
        return false;
    }

    te::net::EventLoopThread client_thread(
        nullptr,
        "RpcClientNoRetryLoop");
    RpcClientOptions options;
    options.enable_retry = false;
    RpcClient client(
        client_thread.StartLoop(),
        te::net::InetAddress("127.0.0.1", server.Port(), false),
        options);
    CallOptions call_options;
    call_options.timeout = std::chrono::seconds{5};
    const auto start = Clock::now();
    const RpcResult result = te::coro::SyncWait(
        client.Call(
            kBlockMethod,
            "disconnect",
            call_options));
    const auto elapsed = Clock::now() - start;
    if (!Check(
            result.status == RpcStatus::kConnectionClosed &&
                elapsed < std::chrono::seconds{3},
            "disabled-retry call did not end on disconnect")) {
        return false;
    }
    if (!Check(
            WaitUntil(
                [&server]() {
                    return server.Server().ActiveConnectionCount() == 0;
                },
                std::chrono::seconds{2}),
            "disconnected client left an active server connection")) {
        return false;
    }

    std::this_thread::sleep_for(std::chrono::milliseconds{100});
    const bool reconnected =
        server.Server().ActiveConnectionCount() != 0;
    const bool handler_released = WaitUntil(
        [&handler_finished]() {
            return handler_finished.load(
                std::memory_order_acquire);
        },
        std::chrono::seconds{3});
    client.Stop();
    return Check(
               !reconnected,
               "disabled retry reconnected after disconnect") &&
           Check(
               handler_released,
               "blocked handler did not finish after disconnect");
}

bool TestConcurrentCallsFromMultipleThreads() {
    TestDeadline deadline{"concurrent calls from multiple threads"};
    TestServer server("RpcClientConcurrentServer");
    if (!Check(
            server.Start(
                0,
                {},
                [](RpcServer& rpc_server) {
                    (void)rpc_server.RegisterMethod(
                        kEchoMethod,
                        EchoHandler());
                }),
            "start concurrent RPC server")) {
        return false;
    }

    te::net::EventLoopThread client_thread(
        nullptr,
        "RpcClientConcurrentLoop");
    RpcClient client(
        client_thread.StartLoop(),
        te::net::InetAddress("127.0.0.1", server.Port(), false));

    constexpr std::size_t kThreads = 8;
    constexpr int kCallsPerThread = 25;
    std::barrier start(kThreads + 1);
    std::atomic<int> failures{0};
    std::vector<std::jthread> callers;
    callers.reserve(kThreads);
    for (std::size_t thread_index = 0;
         thread_index < kThreads;
         ++thread_index) {
        callers.emplace_back(
            [&client,
             &start,
             &failures,
             thread_index]() {
                start.arrive_and_wait();
                for (int call_index = 0;
                     call_index < kCallsPerThread;
                     ++call_index) {
                    CallOptions options;
                    options.timeout = std::chrono::seconds{10};
                    const std::string payload =
                        std::to_string(thread_index) + ":" +
                        std::to_string(call_index);
                    const RpcResult result = te::coro::SyncWait(
                        client.Call(kEchoMethod, payload, options));
                    if (result.status != RpcStatus::kOk ||
                        result.payload != payload) {
                        failures.fetch_add(
                            1,
                            std::memory_order_relaxed);
                    }
                }
            });
    }
    start.arrive_and_wait();
    for (auto& caller : callers) {
        caller.join();
    }

    client.Stop();
    return Check(
        failures.load(std::memory_order_relaxed) == 0,
        "one or more concurrent calls failed");
}

}  // namespace

int main() {
    bool passed = true;
    passed = TestLazyConnectAndBasicCall() && passed;
    passed = TestAutomaticReconnectAfterServerRestart() && passed;
    passed = TestDownServerTimeoutAndCancellation() && passed;
    passed = TestStopDuringConnectAndInflightCall() && passed;
    passed = TestDisabledRetryAfterDisconnect() && passed;
    passed = TestConcurrentCallsFromMultipleThreads() && passed;
    if (!passed) {
        return 1;
    }
    std::puts("rpc_client_test passed");
    return 0;
}
