#include "te/rpc/circuit_breaker.h"
#include "te/rpc/connection_pool.h"
#include "te/rpc/load_balancer.h"
#include "te/rpc/rpc_server.h"

#include "te/coro/async_scope.h"
#include "te/coro/sync_wait.h"
#include "te/coro/task.h"
#include "te/net/buffer.h"
#include "te/net/event_loop.h"
#include "te/net/event_loop_thread.h"
#include "te/net/inet_address.h"
#include "te/rpc/codec.h"
#include "te/rpc/types.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;
using te::rpc::CallOptions;
using te::rpc::CircuitBreaker;
using te::rpc::CircuitBreakerOptions;
using te::rpc::ConnectionPool;
using te::rpc::ConnectionPoolOptions;
using te::rpc::LeastInflightLoadBalancer;
using te::rpc::RpcResult;
using te::rpc::RpcServer;
using te::rpc::RpcServerOptions;
using te::rpc::RpcStatus;

constexpr std::size_t kNodeCount = 3;
constexpr std::size_t kCrashNode = 2;
constexpr std::size_t kSlowNode = 1;
constexpr std::uint32_t kEchoMethod = 1;
constexpr std::uint32_t kHealthMethod = 2;
constexpr std::uint32_t kPressureMethod = 3;
constexpr std::uint32_t kMarkerMethod = 4;
constexpr std::size_t kInflightHighWatermark = 4;
constexpr std::size_t kInflightResumeWatermark = 2;
constexpr std::size_t kOutputHighWatermark = 32 * 1024;
constexpr std::size_t kBaselineConcurrency = 4;
constexpr std::size_t kBurstConcurrency =
    kBaselineConcurrency * 10;
constexpr std::size_t kLargeResponseSize = 256 * 1024;
constexpr std::chrono::milliseconds kSlowDelay{50};

bool Check(bool condition, const char* message) {
    if (!condition) {
        std::fprintf(
            stderr,
            "te_rpc_cluster_fault_test failed: %s\n",
            message);
        return false;
    }
    return true;
}

class Watchdog {
public:
    explicit Watchdog(std::chrono::seconds limit)
        : thread_([this, limit]() {
              std::unique_lock lock(mu_);
              if (!cv_.wait_for(
                      lock,
                      limit,
                      [this]() { return finished_; })) {
                  std::fprintf(
                      stderr,
                      "te_rpc_cluster_fault_test timed out after %llds\n",
                      static_cast<long long>(limit.count()));
                  std::_Exit(EXIT_FAILURE);
              }
          }) {}

    Watchdog(const Watchdog&) = delete;
    Watchdog& operator=(const Watchdog&) = delete;

    ~Watchdog() {
        {
            const std::lock_guard lock(mu_);
            finished_ = true;
        }
        cv_.notify_one();
    }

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

class Fd {
public:
    explicit Fd(int value) noexcept : value_(value) {}

    ~Fd() {
        if (value_ >= 0) {
            ::close(value_);
        }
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

Fd ConnectLoopback(std::uint16_t port) {
    const int fd = ::socket(
        AF_INET,
        SOCK_STREAM | SOCK_CLOEXEC,
        0);
    if (fd < 0) {
        return Fd{-1};
    }
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    if (::inet_pton(AF_INET, "127.0.0.1", &address.sin_addr) != 1 ||
        ::connect(
            fd,
            reinterpret_cast<const sockaddr*>(&address),
            sizeof(address)) != 0) {
        ::close(fd);
        return Fd{-1};
    }
    return Fd{fd};
}

bool SendAll(int fd, std::string_view bytes) {
    std::size_t sent = 0;
    while (sent < bytes.size()) {
        const ssize_t count = ::send(
            fd,
            bytes.data() + sent,
            bytes.size() - sent,
            MSG_NOSIGNAL);
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count <= 0) {
            return false;
        }
        sent += static_cast<std::size_t>(count);
    }
    return true;
}

bool ReceiveSome(int fd, char* data, std::size_t capacity) {
    pollfd descriptor{fd, POLLIN, 0};
    int ready = 0;
    do {
        ready = ::poll(&descriptor, 1, 100);
    } while (ready < 0 && errno == EINTR);
    if (ready <= 0 || (descriptor.revents & POLLIN) == 0) {
        return false;
    }
    ssize_t received = 0;
    do {
        received = ::recv(fd, data, capacity, 0);
    } while (received < 0 && errno == EINTR);
    return received > 0;
}

std::string EncodeRequest(
    std::uint64_t request_id,
    std::uint32_t method_id,
    std::string_view payload = {}) {
    te::rpc::RpcFrameHeader header{};
    header.magic = te::rpc::kProtocolMagic;
    header.version = te::rpc::kProtocolVersion;
    header.req_id = request_id;
    header.method_id = method_id;

    te::net::Buffer buffer;
    te::rpc::RpcCodec codec;
    if (!codec.Encode(header, payload, &buffer)) {
        return {};
    }
    return std::string(buffer.Peek(), buffer.ReadableBytes());
}

struct NodeMetrics {
    std::atomic<std::size_t> echo_started{0};
    std::atomic<std::size_t> marker_started{0};
    std::atomic<bool> slow_entered{false};
    std::atomic<std::size_t> pressure_active{0};
    std::atomic<std::size_t> pressure_started{0};
};

class PressureActiveGuard {
public:
    explicit PressureActiveGuard(NodeMetrics& metrics)
        : metrics_(metrics) {}

    PressureActiveGuard(const PressureActiveGuard&) = delete;
    PressureActiveGuard& operator=(const PressureActiveGuard&) = delete;

    ~PressureActiveGuard() {
        metrics_.pressure_active.fetch_sub(
            1,
            std::memory_order_relaxed);
    }

private:
    NodeMetrics& metrics_;
};

class NodeServer {
public:
    NodeServer(std::size_t index, std::string name)
        : index_(index),
          name_(std::move(name)),
          thread_(nullptr, "ClusterFault-" + name_),
          loop_(thread_.StartLoop()) {}

    ~NodeServer() {
        DisarmPressureGate();
        ReleasePressure(kBurstConcurrency * 4);
        ReleaseSlow();
        Stop();
    }

    NodeServer(const NodeServer&) = delete;
    NodeServer& operator=(const NodeServer&) = delete;

    bool Start(std::uint16_t requested_port = 0) {
        Stop();
        RpcServerOptions options;
        options.worker_threads = 6;
        options.name = name_;
        options.max_inflight_per_connection =
            kInflightHighWatermark;
        options.inflight_resume_watermark =
            kInflightResumeWatermark;
        options.output_high_water_mark =
            kOutputHighWatermark;

        server_ = std::make_unique<RpcServer>(
            loop_,
            te::net::InetAddress(requested_port, true, false),
            std::move(options));
        const bool registered =
            server_->RegisterMethod(
                kEchoMethod,
                [this](std::string payload)
                    -> te::coro::Task<RpcResult> {
                    metrics_.echo_started.fetch_add(
                        1,
                        std::memory_order_relaxed);
                    if (index_ == kSlowNode &&
                        slow_enabled_.load(std::memory_order_acquire)) {
                        std::this_thread::sleep_for(kSlowDelay);
                        metrics_.slow_entered.store(
                            true,
                            std::memory_order_release);
                        std::unique_lock lock(slow_mu_);
                        slow_cv_.wait(
                            lock,
                            [this]() { return slow_released_; });
                    }
                    co_return RpcResult{
                        RpcStatus::kOk,
                        std::to_string(index_) + ":" + std::move(payload)};
                },
                te::rpc::MethodOptions{.offload_to_worker = true}) &&
            server_->RegisterMethod(
                kHealthMethod,
                [](std::string) -> te::coro::Task<RpcResult> {
                    co_return RpcResult{
                        RpcStatus::kOk,
                        "pong"};
                }) &&
            server_->RegisterMethod(
                kPressureMethod,
                [this](std::string payload)
                    -> te::coro::Task<RpcResult> {
                    const std::size_t size =
                        std::stoull(payload);
                    metrics_.pressure_active.fetch_add(
                        1,
                        std::memory_order_relaxed);
                    PressureActiveGuard active_guard(metrics_);
                    metrics_.pressure_started.fetch_add(
                        1,
                        std::memory_order_relaxed);
                    {
                        std::unique_lock lock(pressure_mu_);
                        if (pressure_gated_) {
                            pressure_cv_.wait(
                                lock,
                                [this]() {
                                    return pressure_permits_ > 0;
                                });
                            --pressure_permits_;
                        }
                    }
                    std::this_thread::sleep_for(
                        std::chrono::milliseconds{8});
                    co_return RpcResult{
                        RpcStatus::kOk,
                        std::string(size, 'x')};
                },
                te::rpc::MethodOptions{.offload_to_worker = true}) &&
            server_->RegisterMethod(
                kMarkerMethod,
                [this](std::string payload)
                    -> te::coro::Task<RpcResult> {
                    metrics_.marker_started.fetch_add(
                        1,
                        std::memory_order_relaxed);
                    co_return RpcResult{
                        RpcStatus::kOk,
                        std::move(payload)};
                });
        int saved_errno = 0;
        if (!registered || !server_->Start(&saved_errno)) {
            server_.reset();
            return false;
        }
        port_ = server_->LocalAddress().Port();
        return true;
    }

    void Stop() noexcept {
        if (server_) {
            server_->Stop();
            server_.reset();
        }
    }

    void ArmSlow() {
        {
            const std::lock_guard lock(slow_mu_);
            slow_released_ = false;
        }
        metrics_.slow_entered.store(
            false,
            std::memory_order_release);
        slow_enabled_.store(true, std::memory_order_release);
    }

    void ReleaseSlow() noexcept {
        slow_enabled_.store(false, std::memory_order_release);
        {
            const std::lock_guard lock(slow_mu_);
            slow_released_ = true;
        }
        slow_cv_.notify_all();
    }

    void ArmPressureGate() {
        const std::lock_guard lock(pressure_mu_);
        pressure_gated_ = true;
        pressure_permits_ = 0;
    }

    void ReleasePressure(std::size_t permits) noexcept {
        {
            const std::lock_guard lock(pressure_mu_);
            pressure_permits_ += permits;
        }
        pressure_cv_.notify_all();
    }

    void DisarmPressureGate() noexcept {
        {
            const std::lock_guard lock(pressure_mu_);
            pressure_gated_ = false;
        }
        pressure_cv_.notify_all();
    }

    [[nodiscard]] std::uint16_t Port() const noexcept {
        return port_;
    }

    [[nodiscard]] NodeMetrics& Metrics() noexcept {
        return metrics_;
    }

    [[nodiscard]] const NodeMetrics& Metrics() const noexcept {
        return metrics_;
    }

    [[nodiscard]] RpcServer& Server() noexcept {
        return *server_;
    }

private:
    std::size_t index_;
    std::string name_;
    te::net::EventLoopThread thread_;
    te::net::EventLoop* loop_;
    std::unique_ptr<RpcServer> server_;
    std::uint16_t port_{0};
    NodeMetrics metrics_;
    std::atomic<bool> slow_enabled_{false};
    std::mutex slow_mu_;
    std::condition_variable slow_cv_;
    bool slow_released_{true};
    std::mutex pressure_mu_;
    std::condition_variable pressure_cv_;
    std::size_t pressure_permits_{0};
    bool pressure_gated_{false};
};

struct AttemptLatency {
    std::size_t node{0};
    double milliseconds{0.0};
};

struct DispatchOutcome {
    RpcStatus status{RpcStatus::kConnectionClosed};
    std::array<std::size_t, kNodeCount> attempts{};
    std::vector<AttemptLatency> latencies;
};

class Dispatcher {
public:
    Dispatcher(
        const std::array<ConnectionPool*, kNodeCount>& pools,
        const std::array<CircuitBreaker*, kNodeCount>& breakers,
        LeastInflightLoadBalancer& load_balancer)
        : pools_(pools),
          breakers_(breakers),
          load_balancer_(load_balancer) {}

    te::coro::Task<DispatchOutcome> Dispatch(
        std::uint32_t method_id,
        std::string payload,
        CallOptions options,
        bool allow_failover = true,
        std::optional<std::size_t> forced_node = std::nullopt) {
        DispatchOutcome outcome;
        std::array<bool, kNodeCount> tried{};
        const std::size_t maximum_attempts =
            allow_failover ? kNodeCount : 1;

        for (std::size_t attempt = 0;
             attempt < maximum_attempts;
             ++attempt) {
            te::rpc::HealthyMask candidates(kNodeCount, false);
            for (std::size_t index = 0;
                 index < kNodeCount;
                 ++index) {
                candidates[index] =
                    !tried[index] &&
                    pools_[index]->IsHealthy(0) &&
                    (!forced_node.has_value() ||
                     *forced_node == index);
            }

            auto inflight =
                load_balancer_.Acquire(candidates);
            if (!inflight.has_value()) {
                break;
            }
            const std::size_t index = inflight->Index();
            auto permit = breakers_[index]->TryAcquire();
            if (!permit.has_value()) {
                tried[index] = true;
                continue;
            }

            outcome.attempts[index] += 1;
            const auto started = Clock::now();
            RpcResult result = co_await pools_[index]->Call(
                method_id,
                payload,
                options);
            const auto elapsed = Clock::now() - started;
            breakers_[index]->RecordResult(
                *permit,
                result.status);
            outcome.status = result.status;
            if (result.status == RpcStatus::kOk) {
                outcome.latencies.push_back(
                    AttemptLatency{
                        index,
                        std::chrono::duration<double, std::milli>(
                            elapsed)
                            .count()});
                co_return outcome;
            }
            tried[index] = true;
        }
        co_return outcome;
    }

private:
    std::array<ConnectionPool*, kNodeCount> pools_;
    std::array<CircuitBreaker*, kNodeCount> breakers_;
    LeastInflightLoadBalancer& load_balancer_;
};

struct LoadSpec {
    std::uint32_t method_id{kEchoMethod};
    std::size_t total{0};
    std::size_t workers{1};
    std::string payload;
    std::chrono::milliseconds timeout{2000};
    bool allow_failover{true};
    std::optional<std::size_t> forced_node;
    std::optional<std::size_t> latency_exclude;
};

LoadSpec MakeLoadSpec(
    std::uint32_t method_id,
    std::size_t total,
    std::size_t workers,
    std::string payload,
    std::chrono::milliseconds timeout,
    bool allow_failover = true,
    std::optional<std::size_t> forced_node = std::nullopt,
    std::optional<std::size_t> latency_exclude = std::nullopt) {
    LoadSpec spec;
    spec.method_id = method_id;
    spec.total = total;
    spec.workers = workers;
    spec.payload = std::move(payload);
    spec.timeout = timeout;
    spec.allow_failover = allow_failover;
    spec.forced_node = forced_node;
    spec.latency_exclude = latency_exclude;
    return spec;
}

struct LoadSummary {
    std::size_t requested{0};
    std::size_t succeeded{0};
    std::array<std::size_t, kNodeCount> attempts{};
    std::vector<double> healthy_latencies_ms;

    void Add(const LoadSummary& other) {
        requested += other.requested;
        succeeded += other.succeeded;
        for (std::size_t index = 0;
             index < kNodeCount;
             ++index) {
            attempts[index] += other.attempts[index];
        }
    }
};

te::coro::Task<void> LoadWorker(
    Dispatcher& dispatcher,
    const LoadSpec& spec,
    std::atomic<std::size_t>& next_request,
    std::mutex& summary_mu,
    LoadSummary& summary) {
    while (true) {
        const std::size_t request =
            next_request.fetch_add(1, std::memory_order_relaxed);
        if (request >= spec.total) {
            co_return;
        }

        CallOptions options;
        options.timeout = spec.timeout;
        DispatchOutcome outcome = co_await dispatcher.Dispatch(
            spec.method_id,
            spec.payload,
            options,
            spec.allow_failover,
            spec.forced_node);

        {
            const std::lock_guard lock(summary_mu);
            summary.requested += 1;
            if (outcome.status == RpcStatus::kOk) {
                summary.succeeded += 1;
            }
            for (std::size_t index = 0;
                 index < kNodeCount;
                 ++index) {
                summary.attempts[index] += outcome.attempts[index];
            }
            for (const auto& latency : outcome.latencies) {
                if (!spec.latency_exclude.has_value() ||
                    *spec.latency_exclude != latency.node) {
                    summary.healthy_latencies_ms.push_back(
                        latency.milliseconds);
                }
            }
        }
    }
}

te::coro::Task<void> LoadBatch(
    Dispatcher& dispatcher,
    LoadSpec spec,
    std::shared_ptr<std::promise<LoadSummary>> promise) {
    try {
        te::coro::AsyncScope workers;
        std::atomic<std::size_t> next_request{0};
        std::mutex summary_mu;
        LoadSummary summary;
        for (std::size_t index = 0;
             index < spec.workers;
             ++index) {
            workers.Spawn(LoadWorker(
                dispatcher,
                spec,
                next_request,
                summary_mu,
                summary));
        }
        co_await workers.Join();
        promise->set_value(std::move(summary));
    } catch (...) {
        promise->set_exception(std::current_exception());
    }
    co_return;
}

class PendingLoad {
public:
    explicit PendingLoad(
        std::shared_ptr<te::coro::AsyncScope> scope,
        std::future<LoadSummary> future)
        : scope_(std::move(scope)),
          future_(std::move(future)) {}

    PendingLoad(PendingLoad&&) noexcept = default;
    PendingLoad& operator=(PendingLoad&&) noexcept = default;

    LoadSummary Wait() {
        try {
            LoadSummary summary = future_.get();
            te::coro::SyncWait(scope_->Join());
            return summary;
        } catch (...) {
            te::coro::SyncWait(scope_->Join());
            throw;
        }
    }

private:
    std::shared_ptr<te::coro::AsyncScope> scope_;
    std::future<LoadSummary> future_;
};

PendingLoad StartLoad(
    te::net::EventLoopThread& thread,
    Dispatcher& dispatcher,
    LoadSpec spec) {
    auto promise = std::make_shared<std::promise<LoadSummary>>();
    auto future = promise->get_future();
    auto scope = std::make_shared<te::coro::AsyncScope>();
    const bool queued = thread.QueueIfRunning(
        [scope, promise, &dispatcher, spec = std::move(spec)]() mutable {
            scope->Spawn(
                LoadBatch(dispatcher, std::move(spec), std::move(promise)));
        });
    if (!queued) {
        throw std::runtime_error("client EventLoop is not running");
    }
    return PendingLoad(std::move(scope), std::move(future));
}

LoadSummary RunLoad(
    te::net::EventLoopThread& thread,
    Dispatcher& dispatcher,
    LoadSpec spec) {
    return StartLoad(thread, dispatcher, std::move(spec)).Wait();
}

bool PoolHealthy(
    te::net::EventLoopThread& thread,
    const ConnectionPool& pool) {
    return RunOnLoop(
        thread,
        [&pool]() { return pool.IsHealthy(0); });
}

double Percentile(
    std::vector<double> samples,
    double percentile) {
    if (samples.empty()) {
        return 0.0;
    }
    std::sort(samples.begin(), samples.end());
    const auto rank = std::max(
        static_cast<std::size_t>(
            percentile * samples.size() + 0.999999),
        static_cast<std::size_t>(1));
    return samples[std::min(rank, samples.size()) - 1];
}

bool AllSucceeded(const LoadSummary& summary) {
    return summary.requested > 0 &&
           summary.succeeded == summary.requested;
}

bool StableHealthyLatency(
    const LoadSummary& summary,
    double& p99_ms) {
    p99_ms = Percentile(
        summary.healthy_latencies_ms,
        0.99);
    return p99_ms < 500.0;
}

bool TestClusterFailoverAndBackpressure() {
    Watchdog watchdog(std::chrono::seconds{120});

    std::vector<std::unique_ptr<NodeServer>> nodes;
    nodes.reserve(kNodeCount);
    for (std::size_t index = 0;
         index < kNodeCount;
         ++index) {
        nodes.push_back(std::make_unique<NodeServer>(
            index,
            "cluster-node-" + std::to_string(index)));
        if (!Check(
                nodes.back()->Start(),
                "start fault-cluster node")) {
            return false;
        }
    }

    te::net::EventLoopThread client_thread(
        nullptr,
        "ClusterFaultClient");
    (void)client_thread.StartLoop();

    ConnectionPoolOptions pool_options;
    pool_options.health_check_interval =
        std::chrono::milliseconds{50};
    pool_options.health_check_timeout =
        std::chrono::milliseconds{150};
    pool_options.health_check_method_id = kHealthMethod;
    pool_options.unhealthy_threshold = 4;
    pool_options.healthy_threshold = 2;

    std::vector<std::unique_ptr<ConnectionPool>> pools =
        RunOnLoop(
            client_thread,
            [&nodes, pool_options]() {
                std::vector<std::unique_ptr<ConnectionPool>> created;
                created.reserve(kNodeCount);
                for (std::size_t index = 0;
                     index < kNodeCount;
                     ++index) {
                    ConnectionPoolOptions options = pool_options;
                    options.client_options.name =
                        "cluster-client-" + std::to_string(index);
                    created.push_back(std::make_unique<ConnectionPool>(
                        te::net::EventLoop::GetEventLoopOfCurrentThread(),
                        std::vector<te::net::InetAddress>{
                            te::net::InetAddress(
                                "127.0.0.1",
                                nodes[index]->Port(),
                                false)},
                        std::move(options)));
                }
                return created;
            });

    std::array<ConnectionPool*, kNodeCount> pool_ptrs{};
    for (std::size_t index = 0;
         index < kNodeCount;
         ++index) {
        pool_ptrs[index] = pools[index].get();
    }

    CircuitBreakerOptions breaker_options;
    breaker_options.failure_threshold = 1;
    breaker_options.open_duration =
        std::chrono::milliseconds{200};
    std::array<std::unique_ptr<CircuitBreaker>, kNodeCount> breakers{};
    std::array<CircuitBreaker*, kNodeCount> breaker_ptrs{};
    for (std::size_t index = 0;
         index < kNodeCount;
         ++index) {
        breakers[index] =
            std::make_unique<CircuitBreaker>(breaker_options);
        breaker_ptrs[index] = breakers[index].get();
    }
    LeastInflightLoadBalancer load_balancer(kNodeCount);
    Dispatcher dispatcher(pool_ptrs, breaker_ptrs, load_balancer);

    LoadSummary warmup = RunLoad(
        client_thread,
        dispatcher,
        MakeLoadSpec(
            kEchoMethod,
            24,
            6,
            "warm",
            std::chrono::milliseconds{3000}));
    if (!Check(
            AllSucceeded(warmup),
            "warmup requests did not succeed")) {
        return false;
    }

    const auto baseline = RunLoad(
        client_thread,
        dispatcher,
        MakeLoadSpec(
            kEchoMethod,
            32,
            8,
            "baseline",
            std::chrono::milliseconds{3000}));
    double baseline_p99 = 0.0;
    if (!Check(
            AllSucceeded(baseline) &&
                StableHealthyLatency(baseline, baseline_p99),
            "baseline healthy-node p99 was not stable")) {
        return false;
    }

    nodes[kCrashNode]->Stop();
    const auto crash_probe = RunLoad(
        client_thread,
        dispatcher,
        MakeLoadSpec(
            kEchoMethod,
            1,
            1,
            "crash",
            std::chrono::milliseconds{1000},
            false,
            kCrashNode));
    if (!Check(
            crash_probe.requested == 1 &&
                crash_probe.succeeded == 0 &&
                crash_probe.attempts[kCrashNode] == 1,
            "stopped node did not produce the expected failed attempt") ||
        !Check(
            breakers[kCrashNode]->CurrentState() ==
                CircuitBreaker::State::Open,
            "stopped node did not open its circuit breaker") ||
        !Check(
            WaitUntil(
                [&]() {
                    return !PoolHealthy(
                        client_thread,
                        *pools[kCrashNode]);
                },
                std::chrono::seconds{5}),
            "connection pool did not eject the stopped node")) {
        return false;
    }

    const auto failover_traffic = RunLoad(
        client_thread,
        dispatcher,
        MakeLoadSpec(
            kEchoMethod,
            64,
            8,
            "failover",
            std::chrono::milliseconds{3000}));
    double failover_p99 = 0.0;
    if (!Check(
            AllSucceeded(failover_traffic) &&
                failover_traffic.attempts[kCrashNode] == 0 &&
                StableHealthyLatency(
                    failover_traffic,
                    failover_p99),
            "remaining nodes failed to sustain traffic with stable p99")) {
        return false;
    }

    const std::uint16_t recovered_port =
        nodes[kCrashNode]->Port();
    if (!Check(
            nodes[kCrashNode]->Start(recovered_port),
            "restart node on the original port") ||
        !Check(
            WaitUntil(
                [&]() {
                    return PoolHealthy(
                        client_thread,
                        *pools[kCrashNode]);
                },
                std::chrono::seconds{8}),
            "health checks did not restore the restarted node")) {
        return false;
    }

    const std::size_t node2_echoes_before_recovery =
        nodes[kCrashNode]
            ->Metrics()
            .echo_started.load(std::memory_order_relaxed);
    LoadSummary recovery_traffic{};
    const bool breaker_recovered = WaitUntil(
        [&]() {
            if (breakers[kCrashNode]->CurrentState() ==
                CircuitBreaker::State::Closed) {
                return true;
            }
            recovery_traffic =
                RunLoad(
                    client_thread,
                    dispatcher,
                    MakeLoadSpec(
                        kEchoMethod,
                        8,
                        4,
                        "recover",
                        std::chrono::milliseconds{3000}));
            return AllSucceeded(recovery_traffic) &&
                   breakers[kCrashNode]->CurrentState() ==
                       CircuitBreaker::State::Closed;
        },
        std::chrono::seconds{5});
    if (!Check(
            breaker_recovered &&
                AllSucceeded(recovery_traffic),
            "half-open probe did not close the recovered breaker") ||
        !Check(
            WaitUntil(
                [&]() {
                    return nodes[kCrashNode]
                               ->Metrics()
                               .echo_started.load(
                                   std::memory_order_relaxed) >
                                   node2_echoes_before_recovery;
                },
                std::chrono::seconds{5}),
            "recovered node did not receive traffic") ||
        !Check(
            WaitUntil(
                [&]() {
                    return std::all_of(
                        nodes.begin(),
                        nodes.end(),
                        [](const auto& node) {
                            return node->Server()
                                       .ActiveConnectionCount() == 1;
                        });
                },
                std::chrono::seconds{5}),
            "nodes did not settle to one clean connection")) {
        return false;
    }

    const std::array<std::size_t, kNodeCount> recovery_connections{
        nodes[0]->Server().ActiveConnectionCount(),
        nodes[1]->Server().ActiveConnectionCount(),
        nodes[2]->Server().ActiveConnectionCount()};

    nodes[kSlowNode]->ArmSlow();
    PendingLoad slow_seed = StartLoad(
        client_thread,
        dispatcher,
        MakeLoadSpec(
            kEchoMethod,
            1,
            1,
            "slow-seed",
            std::chrono::milliseconds{5000},
            false,
            kSlowNode));
    if (!Check(
            WaitUntil(
                [&]() {
                    return nodes[kSlowNode]
                        ->Metrics()
                        .slow_entered.load(
                            std::memory_order_acquire);
                },
                std::chrono::seconds{5}),
            "slow worker did not enter the injected delay")) {
        nodes[kSlowNode]->ReleaseSlow();
        slow_seed.Wait();
        return false;
    }

    const auto slow_traffic = RunLoad(
        client_thread,
        dispatcher,
        MakeLoadSpec(
            kEchoMethod,
            48,
            2,
            "while-slow",
            std::chrono::milliseconds{3000},
            true,
            std::nullopt,
            kSlowNode));
    nodes[kSlowNode]->ReleaseSlow();
    const LoadSummary slow_seed_summary = slow_seed.Wait();
    double slow_p99 = 0.0;
    if (!Check(
            AllSucceeded(slow_seed_summary) &&
                AllSucceeded(slow_traffic) &&
                slow_traffic.attempts[kSlowNode] == 0 &&
                StableHealthyLatency(slow_traffic, slow_p99),
            "least-inflight routing did not avoid the blocked node")) {
        return false;
    }

    const auto post_slow = RunLoad(
        client_thread,
        dispatcher,
        MakeLoadSpec(
            kEchoMethod,
            24,
            6,
            "post-slow",
            std::chrono::milliseconds{3000}));
    double post_slow_p99 = 0.0;
    if (!Check(
            AllSucceeded(post_slow) &&
                StableHealthyLatency(post_slow, post_slow_p99),
            "service did not recover after the slow node was released")) {
        return false;
    }

    Fd slow_peer = ConnectLoopback(nodes[0]->Port());
    const std::size_t markers_before =
        nodes[0]
            ->Metrics()
            .marker_started.load(std::memory_order_relaxed);
    if (!Check(
            slow_peer.Get() >= 0 &&
                WaitUntil(
                    [&]() {
                        return nodes[0]
                                   ->Server()
                                   .ActiveConnectionCount() >= 2;
                    },
                    std::chrono::seconds{5}),
            "connect the deliberate slow reader")) {
        return false;
    }

    std::string large_requests;
    for (std::size_t index = 0; index < 64; ++index) {
        large_requests += EncodeRequest(
            index + 1,
            kPressureMethod,
            std::to_string(kLargeResponseSize));
    }
    const std::size_t output_pressure_started_before =
        nodes[0]
            ->Metrics()
            .pressure_started.load(std::memory_order_relaxed);
    if (!Check(
            SendAll(slow_peer.Get(), large_requests) &&
                WaitUntil(
                    [&]() {
                        return nodes[0]
                                   ->Metrics()
                                   .pressure_started.load(
                                       std::memory_order_relaxed) >=
                               output_pressure_started_before + 64 &&
                               nodes[0]
                                   ->Metrics()
                                   .pressure_active.load(
                                       std::memory_order_relaxed) ==
                                   0 &&
                               nodes[0]
                                       ->Server()
                                       .ActiveTaskCount() == 0;
                    },
                    std::chrono::seconds{10}),
            "large response burst did not fill the output path")) {
        return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds{100});

    std::string marker_requests;
    for (std::size_t index = 0; index < 16; ++index) {
        marker_requests += EncodeRequest(
            1000 + index,
            kMarkerMethod,
            "marker");
    }
    const bool markers_sent =
        SendAll(slow_peer.Get(), marker_requests);
    std::this_thread::sleep_for(std::chrono::milliseconds{150});
    const bool output_pause_held_markers =
        nodes[0]
            ->Metrics()
            .marker_started.load(std::memory_order_relaxed) ==
        markers_before;

    std::array<char, 64 * 1024> receive_buffer{};
    const auto drain_deadline =
        Clock::now() + std::chrono::seconds{10};
    while (Clock::now() < drain_deadline &&
           nodes[0]
                   ->Metrics()
                   .marker_started.load(std::memory_order_relaxed) ==
               markers_before) {
        (void)ReceiveSome(
            slow_peer.Get(),
            receive_buffer.data(),
            receive_buffer.size());
    }
    if (!Check(
            markers_sent && output_pause_held_markers &&
                WaitUntil(
                    [&]() {
                        return nodes[0]
                                   ->Metrics()
                                   .marker_started.load(
                                       std::memory_order_relaxed) >
                                   markers_before;
                    },
                    std::chrono::seconds{10}),
            "output high-water mark did not pause and then resume reads")) {
        return false;
    }

    slow_peer.Close();
    if (!Check(
            WaitUntil(
                [&]() {
                    return nodes[0]
                               ->Metrics()
                               .pressure_active.load(
                                   std::memory_order_relaxed) ==
                               0 &&
                           nodes[0]
                                   ->Server()
                                   .ActiveTaskCount() == 0 &&
                           nodes[0]
                                   ->Server()
                                   .ActiveConnectionCount() == 1;
                },
                std::chrono::seconds{5}),
            "slow reader did not leave the cluster before the burst")) {
        return false;
    }

    const std::size_t pressure_started_before =
        nodes[0]
            ->Metrics()
            .pressure_started.load(std::memory_order_relaxed);
    nodes[0]->ArmPressureGate();
    Fd burst_peer = ConnectLoopback(nodes[0]->Port());
    if (!Check(
            burst_peer.Get() >= 0 &&
                WaitUntil(
                    [&]() {
                        return nodes[0]
                                   ->Server()
                                   .ActiveConnectionCount() >= 2;
                    },
                    std::chrono::seconds{5}),
            "connect the ten-times burst peer")) {
        nodes[0]->ReleasePressure(kBurstConcurrency);
        return false;
    }

    std::string initial_pressure_batch;
    for (std::size_t index = 0;
         index < kInflightHighWatermark;
         ++index) {
        initial_pressure_batch += EncodeRequest(
            2000 + index,
            kPressureMethod,
            "1024");
    }
    const auto pressure_started = [&]() {
        return nodes[0]
                   ->Metrics()
                   .pressure_started.load(std::memory_order_relaxed) -
               pressure_started_before;
    };
    if (!Check(
            SendAll(
                burst_peer.Get(),
                initial_pressure_batch) &&
                WaitUntil(
                    [&]() {
                        return pressure_started() ==
                                   kInflightHighWatermark &&
                               nodes[0]
                                       ->Metrics()
                                       .pressure_active.load(
                                           std::memory_order_relaxed) ==
                                   kInflightHighWatermark;
                    },
                    std::chrono::seconds{5}),
            "initial batch did not fill the in-flight high watermark")) {
        nodes[0]->ReleasePressure(kBurstConcurrency);
        return false;
    }

    std::string remaining_pressure_batch;
    for (std::size_t index = kInflightHighWatermark;
         index < kBurstConcurrency;
         ++index) {
        remaining_pressure_batch += EncodeRequest(
            2000 + index,
            kPressureMethod,
            "1024");
    }
    const bool remaining_sent =
        SendAll(burst_peer.Get(), remaining_pressure_batch);
    std::this_thread::sleep_for(std::chrono::milliseconds{100});
    const bool held_at_high_watermark =
        pressure_started() == kInflightHighWatermark;

    nodes[0]->ReleasePressure(1);
    const bool held_above_resume =
        WaitUntil(
            [&]() {
                return nodes[0]
                           ->Metrics()
                           .pressure_active.load(
                               std::memory_order_relaxed) ==
                       kInflightHighWatermark - 1;
            },
            std::chrono::seconds{5}) &&
        pressure_started() == kInflightHighWatermark;

    nodes[0]->ReleasePressure(1);
    const bool resumed_at_low_watermark =
        WaitUntil(
            [&]() {
                return pressure_started() >
                       kInflightHighWatermark;
            },
            std::chrono::seconds{5});
    nodes[0]->ReleasePressure(kBurstConcurrency);
    const bool burst_drained =
        WaitUntil(
            [&]() {
                return pressure_started() == kBurstConcurrency &&
                       nodes[0]
                               ->Metrics()
                               .pressure_active.load(
                                   std::memory_order_relaxed) ==
                           0 &&
                       nodes[0]->Server().ActiveTaskCount() == 0;
            },
            std::chrono::seconds{10});
    burst_peer.Close();
    const bool burst_peer_clean =
        WaitUntil(
            [&]() {
                return nodes[0]
                           ->Server()
                           .ActiveConnectionCount() == 1;
            },
            std::chrono::seconds{5});
    nodes[0]->DisarmPressureGate();
    if (!Check(
            remaining_sent && held_at_high_watermark &&
                held_above_resume && resumed_at_low_watermark &&
                burst_drained && burst_peer_clean,
            "ten-times burst did not follow in-flight hysteresis")) {
        return false;
    }

    const auto post_burst = RunLoad(
        client_thread,
        dispatcher,
        MakeLoadSpec(
            kEchoMethod,
            24,
            kBaselineConcurrency,
            "post-burst",
            std::chrono::milliseconds{3000}));
    double post_burst_p99 = 0.0;
    if (!Check(
            AllSucceeded(post_burst) &&
                StableHealthyLatency(post_burst, post_burst_p99),
            "service did not recover smoothly after the burst")) {
        return false;
    }

    LoadSummary traffic;
    for (const auto& summary : {
             warmup,
             baseline,
             failover_traffic,
             recovery_traffic,
             slow_seed_summary,
             slow_traffic,
             post_slow,
             post_burst}) {
        traffic.Add(summary);
    }
    const double success_rate =
        traffic.requested == 0
            ? 0.0
            : 100.0 *
                  static_cast<double>(traffic.succeeded) /
                  static_cast<double>(traffic.requested);

    std::array<std::size_t, kNodeCount> request_counts{};
    for (std::size_t index = 0;
         index < kNodeCount;
         ++index) {
        request_counts[index] =
            nodes[index]
                ->Metrics()
                .echo_started.load(std::memory_order_relaxed) +
            nodes[index]
                ->Metrics()
                .pressure_started.load(std::memory_order_relaxed) +
            nodes[index]
                ->Metrics()
                .marker_started.load(std::memory_order_relaxed);
    }

    for (const auto& pool : pools) {
        pool->Stop();
    }
    const bool connections_clean = WaitUntil(
        [&]() {
            return std::all_of(
                nodes.begin(),
                nodes.end(),
                [](const auto& node) {
                    return node->Server()
                               .ActiveConnectionCount() == 0 &&
                           node->Server().ActiveTaskCount() == 0;
                });
        },
        std::chrono::seconds{5});
    pools.clear();
    if (!Check(
            connections_clean,
            "connections or tasks remained after pool shutdown")) {
        return false;
    }

    std::printf(
        "metrics: success=%.2f%% (%zu/%zu), "
        "healthy_p99_ms[baseline=%.3f failover=%.3f "
        "slow=%.3f post_burst=%.3f], "
        "requests[node0=%zu node1=%zu node2=%zu], "
        "active_connections_after_recovery=[%zu,%zu,%zu], "
        "active_tasks_after_drain=[0,0,0]\n",
        success_rate,
        traffic.succeeded,
        traffic.requested,
        baseline_p99,
        failover_p99,
        slow_p99,
        post_burst_p99,
        request_counts[0],
        request_counts[1],
        request_counts[2],
        recovery_connections[0],
        recovery_connections[1],
        recovery_connections[2]);
    return true;
}

}  // namespace

int main() {
    try {
        if (!TestClusterFailoverAndBackpressure()) {
            return EXIT_FAILURE;
        }
    } catch (const std::exception& error) {
        std::fprintf(
            stderr,
            "te_rpc_cluster_fault_test exception: %s\n",
            error.what());
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}
