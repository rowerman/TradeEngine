#include "te/rpc/connection_pool.h"

#include "te/coro/async_scope.h"
#include "te/coro/sync_wait.h"
#include "te/coro/task.h"
#include "te/net/event_loop.h"
#include "te/net/event_loop_thread.h"
#include "te/net/inet_address.h"
#include "te/rpc/rpc_server.h"
#include "te/rpc/types.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;
using te::rpc::CallOptions;
using te::rpc::ConnectionPool;
using te::rpc::ConnectionPoolEndpointSnapshot;
using te::rpc::ConnectionPoolOptions;
using te::rpc::MethodHandler;
using te::rpc::RpcResult;
using te::rpc::RpcServer;
using te::rpc::RpcServerOptions;
using te::rpc::RpcStatus;

constexpr std::uint32_t kEchoMethod = 1;
constexpr std::uint32_t kHealthMethod = 2;

bool Check(bool condition, const char* message) {
    if (!condition) {
        std::fprintf(
            stderr,
            "connection_pool_test failed: %s\n",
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
                      "connection_pool_test timed out: %s\n",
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

class TestServer {
public:
    TestServer(
        const char* name,
        int node,
        bool block_echo = false,
        bool block_health = false)
        : thread_(nullptr, name),
          loop_(thread_.StartLoop()),
          node_(node),
          block_echo_(block_echo),
          block_health_(block_health) {}

    ~TestServer() {
        ReleaseEcho();
        ReleaseHealth();
        Stop();
    }

    bool Start(std::uint16_t port) {
        Stop();
        server_ = std::make_unique<RpcServer>(
            loop_,
            te::net::InetAddress(port, true, false),
            RpcServerOptions{});
        (void)server_->RegisterMethod(
            kEchoMethod,
            [this](std::string) -> te::coro::Task<RpcResult> {
                call_count_.fetch_add(1, std::memory_order_relaxed);
                if (block_echo_) {
                    std::unique_lock lock(response_mu_);
                    echo_cv_.wait(
                        lock,
                        [this]() { return echo_released_; });
                }
                co_return RpcResult{
                    RpcStatus::kOk,
                    std::to_string(node_)};
            });
        (void)server_->RegisterMethod(
            kHealthMethod,
            [this](std::string) -> te::coro::Task<RpcResult> {
                probe_count_.fetch_add(1, std::memory_order_relaxed);
                if (block_health_) {
                    std::unique_lock lock(response_mu_);
                    health_cv_.wait(
                        lock,
                        [this]() { return health_released_; });
                }
                co_return RpcResult{
                    RpcStatus::kOk,
                    "pong"};
            });
        int saved_errno = 0;
        if (!server_->Start(&saved_errno)) {
            server_.reset();
            return false;
        }
        port_ = server_->LocalAddress().Port();
        return true;
    }

    void ReleaseEcho() noexcept {
        {
            const std::lock_guard lock(response_mu_);
            echo_released_ = true;
        }
        echo_cv_.notify_all();
    }

    void ReleaseHealth() noexcept {
        {
            const std::lock_guard lock(response_mu_);
            health_released_ = true;
        }
        health_cv_.notify_all();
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

    [[nodiscard]] std::size_t CallCount() const noexcept {
        return call_count_.load(std::memory_order_relaxed);
    }

    [[nodiscard]] std::size_t ProbeCount() const noexcept {
        return probe_count_.load(std::memory_order_relaxed);
    }

private:
    te::net::EventLoopThread thread_;
    te::net::EventLoop* loop_;
    int node_;
    std::uint16_t port_{0};
    bool block_echo_;
    bool block_health_;
    std::unique_ptr<RpcServer> server_;
    std::atomic<std::size_t> call_count_{0};
    std::atomic<std::size_t> probe_count_{0};
    std::mutex response_mu_;
    std::condition_variable echo_cv_;
    std::condition_variable health_cv_;
    bool echo_released_{false};
    bool health_released_{false};
};

template <typename Fn>
auto RunOnLoop(
    te::net::EventLoopThread& thread,
    Fn&& fn) -> std::invoke_result_t<Fn> {
    using Result = std::invoke_result_t<Fn>;
    auto promise = std::make_shared<std::promise<Result>>();
    auto future = promise->get_future();
    const bool queued = thread.QueueIfRunning(
        [promise, callback = std::forward<Fn>(fn)]() mutable {
            try {
                if constexpr (std::is_void_v<Result>) {
                    callback();
                    promise->set_value();
                } else {
                    promise->set_value(callback());
                }
            } catch (...) {
                promise->set_exception(std::current_exception());
            }
        });
    if (!queued) {
        throw std::runtime_error("client EventLoop is not running");
    }
    return future.get();
}

te::coro::Task<void> PoolCallTask(
    ConnectionPool& pool,
    std::shared_ptr<std::promise<RpcResult>> promise,
    std::uint32_t method_id,
    std::string payload,
    CallOptions options) {
    try {
        promise->set_value(co_await pool.Call(
            method_id,
            std::move(payload),
            std::move(options)));
    } catch (...) {
        promise->set_exception(std::current_exception());
    }
    co_return;
}

RpcResult CallOnLoop(
    te::net::EventLoopThread& thread,
    ConnectionPool& pool,
    std::uint32_t method_id,
    std::string payload,
    CallOptions options) {
    auto promise = std::make_shared<std::promise<RpcResult>>();
    auto future = promise->get_future();
    te::coro::AsyncScope scope;
    const bool queued = thread.QueueIfRunning(
        [&pool, promise, scope = &scope, method_id, payload = std::move(payload),
         options = std::move(options)]() mutable {
            scope->Spawn(PoolCallTask(
                pool,
                promise,
                method_id,
                std::move(payload),
                std::move(options)));
        });
    if (!queued) {
        throw std::runtime_error("client EventLoop is not running");
    }
    RpcResult result;
    try {
        result = future.get();
    } catch (...) {
        const auto error = std::current_exception();
        try {
            te::coro::SyncWait(scope.Join());
        } catch (...) {
        }
        std::rethrow_exception(error);
    }
    te::coro::SyncWait(scope.Join());
    return result;
}

RpcResult CallOnLoop(
    te::net::EventLoopThread& thread,
    ConnectionPool& pool,
    std::string payload) {
    CallOptions options;
    options.timeout = std::chrono::seconds{5};
    return CallOnLoop(
        thread,
        pool,
        kEchoMethod,
        std::move(payload),
        options);
}

ConnectionPoolOptions HealthyOptions() {
    ConnectionPoolOptions options;
    options.health_check_interval =
        std::chrono::milliseconds{50};
    options.health_check_timeout =
        std::chrono::milliseconds{150};
    options.health_check_method_id = kHealthMethod;
    options.unhealthy_threshold = 2;
    options.healthy_threshold = 2;
    return options;
}

template <typename Predicate>
bool WaitOnLoop(
    te::net::EventLoopThread& thread,
    Predicate&& predicate,
    std::chrono::milliseconds timeout) {
    const auto deadline = Clock::now() + timeout;
    while (Clock::now() < deadline) {
        if (RunOnLoop(thread, std::forward<Predicate>(predicate))) {
            return true;
        }
        std::this_thread::sleep_for(
            std::chrono::milliseconds{5});
    }
    return false;
}

std::unique_ptr<ConnectionPool> MakePool(
    te::net::EventLoopThread& thread,
    const std::vector<TestServer*>& servers,
    ConnectionPoolOptions options) {
    return RunOnLoop(
        thread,
        [&servers, options = std::move(options)]() mutable {
            std::vector<te::net::InetAddress> endpoints;
            endpoints.reserve(servers.size());
            for (const auto* server : servers) {
                endpoints.emplace_back(
                    "127.0.0.1",
                    server->Port(),
                    false);
            }
            return std::make_unique<ConnectionPool>(
                te::net::EventLoop::GetEventLoopOfCurrentThread(),
                std::move(endpoints),
                std::move(options));
        });
}

bool TestRoundRobinAcrossThreeNodes() {
    TestDeadline deadline{"three-node round robin"};
    std::vector<std::unique_ptr<TestServer>> servers;
    for (int node = 0; node < 3; ++node) {
        servers.push_back(std::make_unique<TestServer>(
            "ConnectionPoolRoundRobinServer",
            node));
        if (!Check(
                servers.back()->Start(0),
                "start round-robin server")) {
            return false;
        }
    }
    std::vector<TestServer*> raw_servers;
    for (const auto& server : servers) {
        raw_servers.push_back(server.get());
    }

    te::net::EventLoopThread client_thread(
        nullptr,
        "ConnectionPoolRoundRobinLoop");
    (void)client_thread.StartLoop();
    ConnectionPoolOptions options = HealthyOptions();
    options.health_check_interval = std::chrono::seconds{5};
    auto pool = MakePool(client_thread, raw_servers, options);

    std::vector<int> hits(3, 0);
    for (int call = 0; call < 9; ++call) {
        const RpcResult result = CallOnLoop(
            client_thread,
            *pool,
            "round-robin");
        if (!Check(
                result.status == RpcStatus::kOk,
                "round-robin call failed")) {
            return false;
        }
        ++hits[static_cast<std::size_t>(
            std::stoi(result.payload))];
    }
    if (!Check(
            hits[0] == 3 && hits[1] == 3 && hits[2] == 3,
            "calls were not distributed evenly across three nodes")) {
        return false;
    }
    const auto snapshots = RunOnLoop(
        client_thread,
        [&pool]() { return pool->EndpointSnapshots(); });
    if (!Check(
            snapshots.size() == 3 &&
                snapshots[0].healthy &&
                snapshots[1].healthy &&
                snapshots[2].healthy,
            "endpoint snapshots did not report three healthy nodes") ||
        !Check(
            RunOnLoop(
                client_thread,
                [&pool]() { return pool->HealthyCount(); }) == 3,
            "healthy count did not include all three nodes")) {
        return false;
    }
    pool->Stop();
    return true;
}

bool TestFailOneNode() {
    TestDeadline deadline{"single-node failure"};
    std::vector<std::unique_ptr<TestServer>> servers;
    for (int node = 0; node < 3; ++node) {
        servers.push_back(std::make_unique<TestServer>(
            "ConnectionPoolFailureServer",
            node));
        if (!Check(
                servers.back()->Start(0),
                "start failure-test server")) {
            return false;
        }
    }
    std::vector<TestServer*> raw_servers;
    for (const auto& server : servers) {
        raw_servers.push_back(server.get());
    }

    te::net::EventLoopThread client_thread(
        nullptr,
        "ConnectionPoolFailureLoop");
    (void)client_thread.StartLoop();
    auto pool = MakePool(
        client_thread,
        raw_servers,
        HealthyOptions());

    servers[1]->Stop();
    if (!Check(
            WaitOnLoop(
                client_thread,
                [&pool]() {
                    return pool->HealthyCount() == 2 &&
                           !pool->IsHealthy(1);
                },
                std::chrono::seconds{10}),
            "failed endpoint was not ejected by health checks")) {
        return false;
    }

    std::vector<int> hits(3, 0);
    for (int call = 0; call < 12; ++call) {
        const RpcResult result = CallOnLoop(
            client_thread,
            *pool,
            "steady");
        if (!Check(
                result.status == RpcStatus::kOk &&
                    result.payload != "1",
                "call failed after one endpoint was ejected")) {
            return false;
        }
        ++hits[static_cast<std::size_t>(
            std::stoi(result.payload))];
    }
    if (!Check(
            hits[0] > 0 && hits[2] > 0 && hits[1] == 0,
            "remaining healthy nodes did not serve the calls")) {
        return false;
    }
    pool->Stop();
    return true;
}

bool TestRecoverNode() {
    TestDeadline deadline{"single-node recovery"};
    std::vector<std::unique_ptr<TestServer>> servers;
    for (int node = 0; node < 3; ++node) {
        servers.push_back(std::make_unique<TestServer>(
            "ConnectionPoolRecoveryServer",
            node));
        if (!Check(
                servers.back()->Start(0),
                "start recovery-test server")) {
            return false;
        }
    }
    std::vector<TestServer*> raw_servers;
    for (const auto& server : servers) {
        raw_servers.push_back(server.get());
    }

    te::net::EventLoopThread client_thread(
        nullptr,
        "ConnectionPoolRecoveryLoop");
    (void)client_thread.StartLoop();
    auto pool = MakePool(
        client_thread,
        raw_servers,
        HealthyOptions());

    const std::uint16_t recovered_port = servers[2]->Port();
    servers[2]->Stop();
    if (!Check(
            WaitOnLoop(
                client_thread,
                [&pool]() { return !pool->IsHealthy(2); },
                std::chrono::seconds{10}),
            "node was not ejected before recovery")) {
        return false;
    }
    if (!Check(
            servers[2]->Start(recovered_port),
            "restart ejected node on the same port") ||
        !Check(
            WaitOnLoop(
                client_thread,
                [&pool]() {
                    return pool->HealthyCount() == 3 &&
                           pool->IsHealthy(2);
                },
                std::chrono::seconds{10}),
            "recovered node did not pass health checks")) {
        return false;
    }

    std::vector<int> hits(3, 0);
    for (int call = 0; call < 12; ++call) {
        const RpcResult result = CallOnLoop(
            client_thread,
            *pool,
            "recovered");
        if (!Check(
                result.status == RpcStatus::kOk,
                "call failed after node recovery")) {
            return false;
        }
        ++hits[static_cast<std::size_t>(
            std::stoi(result.payload))];
    }
    if (!Check(
            hits[0] > 0 && hits[1] > 0 && hits[2] > 0,
            "recovered node did not return to round-robin rotation")) {
        return false;
    }
    pool->Stop();
    return true;
}

bool TestAllNodesUnhealthy() {
    TestDeadline deadline{"all nodes unhealthy"};
    std::vector<std::unique_ptr<TestServer>> servers;
    for (int node = 0; node < 3; ++node) {
        servers.push_back(std::make_unique<TestServer>(
            "ConnectionPoolAllUnhealthyServer",
            node));
        if (!Check(
                servers.back()->Start(0),
                "start all-unhealthy server")) {
            return false;
        }
    }
    std::vector<TestServer*> raw_servers;
    for (const auto& server : servers) {
        raw_servers.push_back(server.get());
    }

    te::net::EventLoopThread client_thread(
        nullptr,
        "ConnectionPoolAllUnhealthyLoop");
    (void)client_thread.StartLoop();
    ConnectionPoolOptions options;
    options.unhealthy_threshold = 2;
    options.healthy_threshold = 2;
    auto pool = MakePool(
        client_thread,
        raw_servers,
        options);
    RunOnLoop(
        client_thread,
        [&pool]() {
            pool->RecordCallResult(
                0,
                RpcStatus::kConnectionClosed);
            pool->RecordCallResult(
                0,
                RpcStatus::kConnectionClosed);
            pool->MarkUnhealthy(1);
            pool->MarkUnhealthy(2);
        });

    const bool selections_empty = RunOnLoop(
        client_thread,
        [&pool]() {
            return pool->HealthyCount() == 0 &&
                   !pool->IsHealthy(0) &&
                   pool->SelectClient() == nullptr;
        });
    const RpcResult result = CallOnLoop(
        client_thread,
        *pool,
        "none");
    if (!Check(
            selections_empty,
            "SelectClient did not return nullptr when all nodes failed") ||
        !Check(
            result.status == RpcStatus::kConnectionClosed,
            "Call did not return kConnectionClosed when all nodes failed")) {
        return false;
    }
    if (!Check(
            RunOnLoop(
                client_thread,
                [&pool]() {
                    pool->RecordCallResult(0, RpcStatus::kOk);
                    const bool still_unhealthy =
                        !pool->IsHealthy(0);
                    pool->RecordCallResult(0, RpcStatus::kOk);
                    return still_unhealthy &&
                           pool->IsHealthy(0) &&
                           pool->HealthyCount() == 1 &&
                           pool->SelectClient() != nullptr;
                }),
            "recorded successes did not restore a healthy endpoint")) {
        return false;
    }
    pool->Stop();
    return true;
}

bool TestNonPositiveTimeout() {
    TestDeadline deadline{"non-positive timeout"};
    TestServer server(
        "ConnectionPoolTimeoutServer",
        0);
    if (!Check(server.Start(0), "start timeout-test server")) {
        return false;
    }
    std::vector<TestServer*> raw_servers{&server};

    te::net::EventLoopThread client_thread(
        nullptr,
        "ConnectionPoolTimeoutLoop");
    (void)client_thread.StartLoop();
    auto pool = MakePool(
        client_thread,
        raw_servers,
        ConnectionPoolOptions{});

    CallOptions options;
    options.timeout = std::chrono::milliseconds{0};
    const RpcResult result = CallOnLoop(
        client_thread,
        *pool,
        kEchoMethod,
        "zero",
        options);
    if (!Check(
            result.status == RpcStatus::kTimeout,
            "non-positive call timeout did not return kTimeout") ||
        !Check(
            server.CallCount() == 0,
            "non-positive call timeout reached the server")) {
        return false;
    }

    pool->Stop();

    ConnectionPoolOptions probe_options;
    probe_options.health_check_interval =
        std::chrono::milliseconds{10};
    probe_options.health_check_timeout =
        std::chrono::milliseconds{0};
    probe_options.health_check_method_id = kHealthMethod;
    probe_options.unhealthy_threshold = 1;
    probe_options.healthy_threshold = 1;
    auto probe_pool = MakePool(
        client_thread,
        raw_servers,
        probe_options);
    if (!Check(
            WaitOnLoop(
                client_thread,
                [&probe_pool]() {
                    return probe_pool->HealthyCount() == 0;
                },
                std::chrono::seconds{2}),
            "non-positive probe timeout did not fail safely") ||
        !Check(
            server.ProbeCount() == 0,
            "non-positive probe timeout reached the server")) {
        return false;
    }
    probe_pool->Stop();
    return true;
}

bool TestClientSemanticErrorsDoNotEject() {
    TestDeadline deadline{"client semantic errors"};
    TestServer server(
        "ConnectionPoolSemanticServer",
        0);
    if (!Check(server.Start(0), "start semantic-error server")) {
        return false;
    }
    std::vector<TestServer*> raw_servers{&server};
    te::net::EventLoopThread client_thread(
        nullptr,
        "ConnectionPoolSemanticLoop");
    (void)client_thread.StartLoop();
    ConnectionPoolOptions options;
    options.unhealthy_threshold = 1;
    auto pool = MakePool(client_thread, raw_servers, options);

    const bool healthy = RunOnLoop(
        client_thread,
        [&pool]() {
            for (const auto status : {
                     RpcStatus::kBadRequest,
                     RpcStatus::kMethodNotFound,
                     RpcStatus::kCancelled,
                     RpcStatus::kLoopStopped}) {
                pool->RecordCallResult(0, status);
            }
            const auto snapshot = pool->EndpointSnapshots();
            return pool->HealthyCount() == 1 &&
                   pool->IsHealthy(0) &&
                   snapshot[0].healthy &&
                   snapshot[0].consecutive_failures == 0 &&
                   snapshot[0].consecutive_successes == 0;
        });
    pool->Stop();
    return Check(
        healthy,
        "client semantic or loop-stopped errors ejected an endpoint");
}

bool TestIdempotentStop() {
    TestDeadline deadline{"idempotent stop"};
    std::vector<std::unique_ptr<TestServer>> servers;
    for (int node = 0; node < 3; ++node) {
        servers.push_back(std::make_unique<TestServer>(
            "ConnectionPoolStopServer",
            node));
        if (!Check(
                servers.back()->Start(0),
                "start stop-test server")) {
            return false;
        }
    }
    std::vector<TestServer*> raw_servers;
    for (const auto& server : servers) {
        raw_servers.push_back(server.get());
    }

    te::net::EventLoopThread client_thread(
        nullptr,
        "ConnectionPoolStopLoop");
    (void)client_thread.StartLoop();
    ConnectionPoolOptions options = HealthyOptions();
    options.health_check_interval =
        std::chrono::milliseconds{40};
    options.health_check_timeout =
        std::chrono::milliseconds{50};
    auto pool = MakePool(
        client_thread,
        raw_servers,
        options);

    const auto probe_deadline =
        Clock::now() + std::chrono::seconds{5};
    while (Clock::now() < probe_deadline &&
           std::all_of(
               raw_servers.begin(),
               raw_servers.end(),
               [](const TestServer* server) {
                   return server->ProbeCount() == 0;
               })) {
        std::this_thread::sleep_for(
            std::chrono::milliseconds{5});
    }

    std::vector<std::thread> stoppers;
    for (int index = 0; index < 4; ++index) {
        stoppers.emplace_back(
            [&pool]() { pool->Stop(); });
    }
    for (auto& stopper : stoppers) {
        stopper.join();
    }
    pool->Stop();
    std::vector<std::size_t> probe_counts;
    probe_counts.reserve(raw_servers.size());
    for (const auto* server : raw_servers) {
        probe_counts.push_back(server->ProbeCount());
    }
    std::this_thread::sleep_for(
        std::chrono::milliseconds{200});
    for (std::size_t index = 0; index < raw_servers.size(); ++index) {
        if (!Check(
                raw_servers[index]->ProbeCount() ==
                    probe_counts[index],
                "additional health probes ran after terminal Stop")) {
            return false;
        }
    }
    return true;
}

bool TestStopInFlightCall() {
    TestDeadline deadline{"stop in-flight call"};
    TestServer server(
        "ConnectionPoolInFlightCallServer",
        0,
        true);
    if (!Check(
            server.Start(0),
            "start in-flight-call server")) {
        return false;
    }
    std::vector<TestServer*> raw_servers{&server};
    te::net::EventLoopThread client_thread(
        nullptr,
        "ConnectionPoolInFlightCallLoop");
    (void)client_thread.StartLoop();
    auto pool = MakePool(
        client_thread,
        raw_servers,
        ConnectionPoolOptions{});

    std::atomic<bool> failed{false};
    RpcStatus status = RpcStatus::kInternalError;
    std::thread caller(
        [&]() {
            try {
                const auto result = CallOnLoop(
                    client_thread,
                    *pool,
                    "in flight");
                status = result.status;
            } catch (...) {
                failed.store(true, std::memory_order_release);
            }
        });
    const auto call_deadline =
        Clock::now() + std::chrono::seconds{5};
    while (Clock::now() < call_deadline &&
           server.CallCount() == 0) {
        std::this_thread::sleep_for(
            std::chrono::milliseconds{5});
    }
    const bool call_started = server.CallCount() > 0;
    pool->Stop();
    server.ReleaseEcho();
    caller.join();
    return Check(
               call_started,
               "in-flight call did not reach the server") &&
           Check(
               !failed.load(std::memory_order_acquire),
               "in-flight call threw during concurrent Stop") &&
           Check(
               status != RpcStatus::kInternalError,
               "in-flight call did not complete with an RPC status");
}

bool TestPostStopOwnerThreadReads() {
    TestDeadline deadline{"post-stop owner reads"};
    TestServer server(
        "ConnectionPoolPostStopServer",
        0);
    if (!Check(
            server.Start(0),
            "start post-stop server")) {
        return false;
    }
    std::vector<TestServer*> raw_servers{&server};
    te::net::EventLoopThread client_thread(
        nullptr,
        "ConnectionPoolPostStopLoop");
    (void)client_thread.StartLoop();
    auto pool = MakePool(
        client_thread,
        raw_servers,
        ConnectionPoolOptions{});
    pool->Stop();

    try {
        const bool stopped = RunOnLoop(
            client_thread,
            [&pool]() {
                const auto snapshots =
                    pool->EndpointSnapshots();
                return pool->HealthyCount() == 0 &&
                       !pool->IsHealthy(0) &&
                       snapshots.size() == 1 &&
                       !snapshots[0].healthy &&
                       !snapshots[0].health_probe_in_progress;
            });
        const RpcResult result = CallOnLoop(
            client_thread,
            *pool,
            "after stop");
        return Check(
                   stopped,
                   "post-stop owner reads returned stale health") &&
               Check(
                   result.status ==
                       RpcStatus::kConnectionClosed,
                   "post-stop call was not rejected");
    } catch (const std::logic_error&) {
        return Check(
            false,
            "post-stop owner read threw std::logic_error");
    }
}

bool TestStopSlowHealthProbe() {
    TestDeadline deadline{"stop slow health probe"};
    TestServer server(
        "ConnectionPoolSlowProbeServer",
        0,
        false,
        true);
    if (!Check(
            server.Start(0),
            "start slow-probe server")) {
        return false;
    }
    std::vector<TestServer*> raw_servers{&server};
    te::net::EventLoopThread client_thread(
        nullptr,
        "ConnectionPoolSlowProbeLoop");
    (void)client_thread.StartLoop();
    ConnectionPoolOptions options;
    options.health_check_interval =
        std::chrono::milliseconds{10};
    options.health_check_timeout =
        std::chrono::seconds{5};
    options.health_check_method_id = kHealthMethod;
    auto pool = MakePool(
        client_thread,
        raw_servers,
        options);

    const bool probe_started = WaitOnLoop(
        client_thread,
        [&pool, &server]() {
            const auto snapshots =
                pool->EndpointSnapshots();
            return server.ProbeCount() > 0 &&
                   snapshots.size() == 1 &&
                   snapshots[0].health_probe_in_progress;
        },
        std::chrono::seconds{5});
    pool->Stop();
    server.ReleaseHealth();
    return Check(
        probe_started,
        "slow health probe was not active before Stop");
}

bool TestOwnerThreadEnforcement() {
    TestDeadline deadline{"owner-thread enforcement"};
    TestServer server(
        "ConnectionPoolThreadServer",
        0);
    if (!Check(server.Start(0), "start thread-test server")) {
        return false;
    }
    std::vector<TestServer*> raw_servers{&server};
    te::net::EventLoopThread client_thread(
        nullptr,
        "ConnectionPoolThreadLoop");
    (void)client_thread.StartLoop();
    auto pool = MakePool(
        client_thread,
        raw_servers,
        ConnectionPoolOptions{});

    bool threw = false;
    try {
        (void)pool->SelectClient();
    } catch (const std::logic_error&) {
        threw = true;
    }
    if (!Check(
            threw,
            "off-loop SelectClient was not rejected")) {
        return false;
    }
    pool->Stop();
    return true;
}

}  // namespace

int main() {
    try {
        if (!TestRoundRobinAcrossThreeNodes() ||
            !TestFailOneNode() ||
            !TestRecoverNode() ||
            !TestAllNodesUnhealthy() ||
            !TestNonPositiveTimeout() ||
            !TestClientSemanticErrorsDoNotEject() ||
            !TestIdempotentStop() ||
            !TestStopInFlightCall() ||
            !TestPostStopOwnerThreadReads() ||
            !TestStopSlowHealthProbe() ||
            !TestOwnerThreadEnforcement()) {
            return 1;
        }
    } catch (const std::exception& error) {
        std::fprintf(
            stderr,
            "connection_pool_test exception: %s\n",
            error.what());
        return 1;
    }

    std::puts("connection_pool_test passed");
    return 0;
}
