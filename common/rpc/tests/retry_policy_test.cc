#include "te/rpc/retry_policy.h"

#include "te/coro/sync_wait.h"
#include "te/coro/task.h"
#include "te/net/event_loop.h"
#include "te/net/event_loop_thread.h"
#include "te/net/inet_address.h"
#include "te/net/tcp_client.h"
#include "te/rpc/event_loop_executor.h"
#include "te/rpc/rpc_channel.h"
#include "te/rpc/rpc_server.h"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;
using te::rpc::CallOptions;
using te::rpc::EventLoopExecutor;
using te::rpc::RpcChannel;
using te::rpc::RpcResult;
using te::rpc::RpcServer;
using te::rpc::RpcStatus;
using te::rpc::RetryPolicy;
using te::rpc::RetryPolicyOptions;

bool Check(bool condition, const char* message) {
    if (!condition) {
        std::fprintf(
            stderr,
            "retry_policy_test failed: %s\n",
            message);
        return false;
    }
    return true;
}

template <typename Predicate>
bool WaitUntil(
    Predicate&& predicate,
    std::chrono::milliseconds timeout) {
    const auto deadline = Clock::now() + timeout;
    while (!predicate()) {
        if (Clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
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
                      std::chrono::seconds{60},
                      [this]() { return finished_; })) {
                  std::fprintf(
                      stderr,
                      "retry_policy_test timed out: %s\n",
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

class LoopFixture {
public:
    LoopFixture()
        : thread_(nullptr, "RetryPolicyTestLoop"),
          loop_(thread_.StartLoop()),
          executor_(loop_) {}

    [[nodiscard]] EventLoopExecutor& Executor() noexcept {
        return executor_;
    }

private:
    te::net::EventLoopThread thread_;
    te::net::EventLoop* loop_;
    EventLoopExecutor executor_;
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

    [[nodiscard]] bool WaitFor(
        std::chrono::milliseconds timeout,
        RpcResult* result) {
        std::unique_lock lock(mu_);
        if (!cv_.wait_for(
                lock,
                timeout,
                [this]() { return ready_; })) {
            return false;
        }
        *result = std::move(*result_);
        return true;
    }

private:
    std::mutex mu_;
    std::condition_variable cv_;
    std::optional<RpcResult> result_;
    bool ready_{false};
};

bool TestRetryPolicyChoicesAndBackoff() {
    TestDeadline deadline{"policy choices and backoff"};

    const std::array retryable{
        RpcStatus::kTimeout,
        RpcStatus::kConnectionClosed,
        RpcStatus::kOverloaded,
        RpcStatus::kInternalError,
    };
    for (const auto status : retryable) {
        if (!Check(
                te::rpc::IsRetryableStatus(status),
                "default retryable status was rejected")) {
            return false;
        }
    }

    const std::array non_retryable{
        RpcStatus::kOk,
        RpcStatus::kBadRequest,
        RpcStatus::kMethodNotFound,
        RpcStatus::kCancelled,
        RpcStatus::kCircuitOpen,
        RpcStatus::kLoopStopped,
        RpcStatus::kCrcMismatch,
        RpcStatus::kProtocolError,
    };
    for (const auto status : non_retryable) {
        if (!Check(
                !te::rpc::IsRetryableStatus(status),
                "default non-retryable status was accepted")) {
            return false;
        }
    }

    RetryPolicyOptions options;
    options.initial_backoff = std::chrono::milliseconds{10};
    options.max_backoff = std::chrono::milliseconds{25};
    options.backoff_multiplier = 2.0;
    options.jitter = 0.0;
    const RetryPolicy policy(options);
    if (!Check(
            policy.BackoffForAttempt(0) ==
                    std::chrono::milliseconds{10} &&
                policy.BackoffForAttempt(1) ==
                    std::chrono::milliseconds{20} &&
                policy.BackoffForAttempt(2) ==
                    std::chrono::milliseconds{25} &&
                policy.BackoffForAttempt(1000000) ==
                    std::chrono::milliseconds{25},
            "backoff did not double, clamp, or remain overflow-safe")) {
        return false;
    }

    RetryPolicyOptions custom_options;
    custom_options.retryable_status =
        [](RpcStatus status) {
            return status == RpcStatus::kCrcMismatch;
        };
    const RetryPolicy custom_policy(custom_options);
    return Check(
        custom_policy.IsRetryable(RpcStatus::kCrcMismatch) &&
            !custom_policy.IsRetryable(RpcStatus::kInternalError),
        "custom retryable status predicate was not used");
}

bool TestRetryPolicyValidationAndClamping() {
    TestDeadline deadline{"policy validation and clamping"};

    for (const auto multiplier : std::array{
             std::numeric_limits<double>::quiet_NaN(),
             std::numeric_limits<double>::infinity(),
             0.0,
             -1.0}) {
        RetryPolicyOptions options;
        options.backoff_multiplier = multiplier;
        bool rejected = false;
        try {
            (void)RetryPolicy(options);
        } catch (const std::invalid_argument&) {
            rejected = true;
        }
        if (!Check(
                rejected,
                "invalid backoff multiplier was accepted")) {
            return false;
        }
    }

    RetryPolicyOptions options;
    options.initial_backoff = std::chrono::milliseconds{80};
    options.max_backoff = std::chrono::milliseconds{25};
    const RetryPolicy policy(options);
    return Check(
        policy.Options().initial_backoff ==
                std::chrono::milliseconds{25} &&
            policy.Options().max_backoff ==
                std::chrono::milliseconds{25} &&
            policy.BackoffForAttempt(0) ==
                std::chrono::milliseconds{25} &&
            policy.BackoffForAttempt(10) ==
                std::chrono::milliseconds{25},
        "clamped backoff options and computed delays differed");
}

bool TestExecutionRules() {
    TestDeadline deadline{"execution rules"};
    LoopFixture loop;
    RetryPolicyOptions policy_options;
    policy_options.initial_backoff = std::chrono::milliseconds{0};
    policy_options.max_backoff = std::chrono::milliseconds{0};
    const RetryPolicy policy(policy_options);

    {
        CallOptions options;
        options.timeout = std::chrono::seconds{2};
        options.idempotent = false;
        options.max_retries = 3;
        int attempts = 0;
        const auto result = te::coro::SyncWait(
            te::rpc::ExecuteWithRetry(
                loop.Executor(),
                policy,
                options,
                [&attempts](CallOptions) -> te::coro::Task<RpcResult> {
                    ++attempts;
                    co_return RpcResult{
                        RpcStatus::kConnectionClosed,
                        {}};
                }));
        if (!Check(
                attempts == 1 &&
                    result.status == RpcStatus::kConnectionClosed,
                "non-idempotent call was retried")) {
            return false;
        }
    }

    {
        CallOptions options;
        options.timeout = std::chrono::seconds{2};
        options.idempotent = true;
        options.max_retries = 3;
        int attempts = 0;
        const auto result = te::coro::SyncWait(
            te::rpc::ExecuteWithRetry(
                loop.Executor(),
                policy,
                options,
                [&attempts](CallOptions) -> te::coro::Task<RpcResult> {
                    ++attempts;
                    co_return RpcResult{
                        RpcStatus::kInternalError,
                        {}};
                }));
        if (!Check(
                attempts == 4 &&
                    result.status == RpcStatus::kInternalError,
                "max_retries did not allow the initial call plus retries")) {
            return false;
        }
    }

    const std::array semantic_or_terminal{
        RpcStatus::kBadRequest,
        RpcStatus::kMethodNotFound,
        RpcStatus::kCancelled,
        RpcStatus::kLoopStopped,
    };
    for (const auto status : semantic_or_terminal) {
        CallOptions options;
        options.timeout = std::chrono::seconds{2};
        options.idempotent = true;
        options.max_retries = 3;
        int attempts = 0;
        const auto result = te::coro::SyncWait(
            te::rpc::ExecuteWithRetry(
                loop.Executor(),
                policy,
                options,
                [&attempts, status](
                    CallOptions) -> te::coro::Task<RpcResult> {
                    ++attempts;
                    co_return RpcResult{status, {}};
                }));
        if (!Check(
                attempts == 1 && result.status == status,
                "non-retryable semantic or terminal status was retried")) {
            return false;
        }
    }

    return true;
}

bool TestTemporaryRetryPolicyLifetime() {
    TestDeadline deadline{"temporary retry policy lifetime"};
    LoopFixture loop;
    RetryPolicyOptions policy_options;
    policy_options.initial_backoff = std::chrono::milliseconds::zero();
    policy_options.max_backoff = std::chrono::milliseconds::zero();

    CallOptions options;
    options.timeout = std::chrono::seconds{2};
    options.idempotent = true;
    options.max_retries = 1;
    int attempts = 0;
    auto task = te::rpc::ExecuteWithRetry(
        loop.Executor(),
        RetryPolicy{policy_options},
        options,
        [&attempts](CallOptions) -> te::coro::Task<RpcResult> {
            ++attempts;
            if (attempts == 1) {
                co_return RpcResult{
                    RpcStatus::kConnectionClosed,
                    {}};
            }
            co_return RpcResult{RpcStatus::kOk, {}};
        });
    const auto result = te::coro::SyncWait(std::move(task));
    return Check(
        attempts == 2 && result.status == RpcStatus::kOk,
        "temporary retry policy did not survive until resumed");
}

bool TestTimeoutsAndBackoffBudgets() {
    TestDeadline deadline{"timeouts and backoff budgets"};
    LoopFixture loop;

    for (const auto timeout : {
             std::chrono::milliseconds{0},
             std::chrono::milliseconds{-1}}) {
        CallOptions options;
        options.timeout = timeout;
        options.idempotent = true;
        options.max_retries = 3;
        int attempts = 0;
        const RetryPolicy policy;
        const auto result = te::coro::SyncWait(
            te::rpc::ExecuteWithRetry(
                loop.Executor(),
                policy,
                options,
                [&attempts](CallOptions) -> te::coro::Task<RpcResult> {
                    ++attempts;
                    co_return RpcResult{RpcStatus::kOk, {}};
                }));
        if (!Check(
                attempts == 0 && result.status == RpcStatus::kTimeout,
                "non-positive timeout invoked an attempt")) {
            return false;
        }
    }

    for (const auto timeout : std::array{
             std::chrono::milliseconds{2000},
             std::chrono::milliseconds{0}}) {
        CallOptions options;
        options.timeout = timeout;
        std::stop_source stop_source;
        stop_source.request_stop();
        options.stop_token = stop_source.get_token();
        int attempts = 0;
        const RetryPolicy policy;
        const auto result = te::coro::SyncWait(
            te::rpc::ExecuteWithRetry(
                loop.Executor(),
                policy,
                options,
                [&attempts](CallOptions) -> te::coro::Task<RpcResult> {
                    ++attempts;
                    co_return RpcResult{RpcStatus::kOk, {}};
                }));
        if (!Check(
                attempts == 0 &&
                    result.status == RpcStatus::kCancelled,
                "pre-cancelled request was not reported as cancelled")) {
            return false;
        }
    }

    {
        RetryPolicyOptions policy_options;
        policy_options.initial_backoff = std::chrono::milliseconds{20};
        policy_options.max_backoff = std::chrono::milliseconds{20};
        const RetryPolicy policy(policy_options);
        CallOptions options;
        options.timeout = std::chrono::seconds{2};
        options.idempotent = true;
        options.max_retries = 1;
        std::array<std::chrono::milliseconds, 2> observed_timeouts{};
        int attempts = 0;
        const auto result = te::coro::SyncWait(
            te::rpc::ExecuteWithRetry(
                loop.Executor(),
                policy,
                options,
                [&attempts, &observed_timeouts](
                    CallOptions attempt_options) -> te::coro::Task<RpcResult> {
                    observed_timeouts[attempts++] =
                        attempt_options.timeout;
                    if (attempts == 1) {
                        co_return RpcResult{
                            RpcStatus::kConnectionClosed,
                            {}};
                    }
                    co_return RpcResult{RpcStatus::kOk, {}};
                }));
        if (!Check(
                result.status == RpcStatus::kOk &&
                    attempts == 2 &&
                    observed_timeouts[1] < observed_timeouts[0],
                "retry timeout budget did not shrink")) {
            return false;
        }
    }

    RetryPolicyOptions policy_options;
    policy_options.initial_backoff = std::chrono::seconds{5};
    policy_options.max_backoff = std::chrono::seconds{5};
    const RetryPolicy policy(policy_options);
    CallOptions options;
    options.timeout = std::chrono::milliseconds{120};
    options.idempotent = true;
    options.max_retries = 3;
    int attempts = 0;
    const auto start = Clock::now();
    const auto result = te::coro::SyncWait(
        te::rpc::ExecuteWithRetry(
            loop.Executor(),
            policy,
            options,
            [&attempts](CallOptions) -> te::coro::Task<RpcResult> {
                ++attempts;
                co_return RpcResult{
                    RpcStatus::kConnectionClosed,
                    {}};
            }));
    if (!Check(
            attempts == 1 &&
                result.status == RpcStatus::kTimeout &&
                Clock::now() - start < std::chrono::milliseconds{500},
            "insufficient retry budget slept past the deadline")) {
        return false;
    }

    policy_options.initial_backoff = std::chrono::seconds{10};
    policy_options.max_backoff = std::chrono::seconds{10};
    const RetryPolicy cancellable_policy(policy_options);
    options.timeout = std::chrono::seconds{30};
    std::stop_source stop_source;
    options.stop_token = stop_source.get_token();
    std::atomic<bool> attempt_started{false};
    ResultBox result_box;
    std::jthread worker(
        [&loop,
         &cancellable_policy,
         options,
         &attempt_started,
         &result_box]() {
            result_box.Set(te::coro::SyncWait(
                te::rpc::ExecuteWithRetry(
                    loop.Executor(),
                    cancellable_policy,
                    options,
                    [&attempt_started](
                        CallOptions) -> te::coro::Task<RpcResult> {
                        attempt_started.store(
                            true,
                            std::memory_order_release);
                        co_return RpcResult{
                            RpcStatus::kConnectionClosed,
                            {}};
                    })));
        });
    if (!Check(
            WaitUntil(
                [&attempt_started]() {
                    return attempt_started.load(
                        std::memory_order_acquire);
                },
                std::chrono::seconds{2}),
            "cancellation test did not reach backoff")) {
        return false;
    }

    std::this_thread::sleep_for(std::chrono::milliseconds{20});
    const auto cancel_start = Clock::now();
    stop_source.request_stop();
    RpcResult cancelled;
    const bool completed =
        result_box.WaitFor(std::chrono::seconds{2}, &cancelled);
    worker.join();
    if (!Check(
            completed &&
                cancelled.status == RpcStatus::kCancelled &&
                Clock::now() - cancel_start < std::chrono::seconds{1},
            "cancellation did not promptly interrupt backoff")) {
        return false;
    }

    LoopFixture stopped_loop;
    stopped_loop.Executor().Invalidate();
    policy_options.initial_backoff = std::chrono::milliseconds{1};
    policy_options.max_backoff = std::chrono::milliseconds{1};
    const RetryPolicy stopped_policy(policy_options);
    CallOptions stopped_options;
    stopped_options.timeout = std::chrono::seconds{2};
    stopped_options.idempotent = true;
    stopped_options.max_retries = 1;
    const auto stopped_result = te::coro::SyncWait(
        te::rpc::ExecuteWithRetry(
            stopped_loop.Executor(),
            stopped_policy,
            stopped_options,
            [](CallOptions) -> te::coro::Task<RpcResult> {
                co_return RpcResult{
                    RpcStatus::kConnectionClosed,
                    {}};
            }));
    return Check(
        stopped_result.status == RpcStatus::kLoopStopped,
        "stopped loop during AsyncSleep leaked or mapped incorrectly");
}

class TestServer {
public:
    explicit TestServer(const char* name)
        : thread_(nullptr, name),
          loop_(thread_.StartLoop()) {}

    ~TestServer() {
        Stop();
    }

    bool Start(
        std::function<void(RpcServer&)> configure) {
        server_ = std::make_unique<RpcServer>(
            loop_,
            te::net::InetAddress(0, true, false));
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

    [[nodiscard]] te::net::EventLoop* Loop() const noexcept {
        return loop_;
    }

    [[nodiscard]] std::uint16_t Port() const noexcept {
        return port_;
    }

private:
    te::net::EventLoopThread thread_;
    te::net::EventLoop* loop_;
    std::unique_ptr<RpcServer> server_;
    std::uint16_t port_{0};
};

class ChannelClient {
public:
    explicit ChannelClient(std::uint16_t port)
        : thread_(nullptr, "RetryPolicyChannelClient"),
          loop_(thread_.StartLoop()),
          executor_(loop_),
          client_(
              loop_,
              te::net::InetAddress("127.0.0.1", port, false),
              "RetryPolicyChannelClientTcp") {
        client_.SetConnectionCallback(
            [this](const te::net::TcpConnectionPtr& connection) {
                HandleConnection(connection);
            });
        client_.SetMessageCallback(
            [this](
                const te::net::TcpConnectionPtr& connection,
                te::net::Buffer* buffer,
                te::net::Timestamp) {
                const auto channel = Channel();
                if (channel) {
                    channel->OnMessage(connection, buffer);
                }
            });
        client_.Connect();
    }

    ~ChannelClient() {
        client_.Stop();
        if (connected_.load(std::memory_order_acquire)) {
            client_.Disconnect();
            (void)WaitUntil(
                [this]() {
                    return !connected_.load(
                        std::memory_order_acquire);
                },
                std::chrono::seconds{5});
        }
        std::shared_ptr<RpcChannel> channel;
        {
            const std::lock_guard lock(channel_mu_);
            channel = std::move(channel_);
        }
        channel.reset();
        executor_.Invalidate();
    }

    ChannelClient(const ChannelClient&) = delete;
    ChannelClient& operator=(const ChannelClient&) = delete;

    [[nodiscard]] EventLoopExecutor& Executor() noexcept {
        return executor_;
    }

    [[nodiscard]] std::shared_ptr<RpcChannel> Channel() const {
        const std::lock_guard lock(channel_mu_);
        return channel_;
    }

private:
    void HandleConnection(
        const te::net::TcpConnectionPtr& connection) {
        if (connection->Connected()) {
            auto channel =
                RpcChannel::Create(connection, executor_);
            {
                const std::lock_guard lock(channel_mu_);
                channel_ = std::move(channel);
            }
            connected_.store(true, std::memory_order_release);
            return;
        }
        if (connection->Disconnected()) {
            std::shared_ptr<RpcChannel> channel;
            {
                const std::lock_guard lock(channel_mu_);
                channel = std::move(channel_);
            }
            if (channel) {
                channel->OnClose(connection);
            }
            connected_.store(false, std::memory_order_release);
        }
    }

    te::net::EventLoopThread thread_;
    te::net::EventLoop* loop_;
    EventLoopExecutor executor_;
    mutable std::mutex channel_mu_;
    std::shared_ptr<RpcChannel> channel_;
    std::atomic<bool> connected_{false};
    te::net::TcpClient client_;
};

bool TestLateReplyIsolation() {
    TestDeadline deadline{"late reply isolation"};
    constexpr std::uint32_t kRetryMethod = 17;

    TestServer server("RetryPolicyLateReplyServer");
    EventLoopExecutor server_executor(server.Loop());
    std::atomic<std::uint32_t> handler_calls{0};
    std::atomic<bool> first_reply_returned{false};
    const te::rpc::MethodHandler handler =
        [&server_executor,
         &handler_calls,
         &first_reply_returned](
            std::string payload) -> te::coro::Task<RpcResult> {
        const auto call =
            handler_calls.fetch_add(1, std::memory_order_acq_rel);
        if (call == 0) {
            co_await te::rpc::AsyncSleep(
                server_executor,
                std::chrono::milliseconds{500});
            first_reply_returned.store(true, std::memory_order_release);
            co_return RpcResult{
                RpcStatus::kOk,
                "payload-A:" + payload};
        }
        if (call == 1) {
            while (!first_reply_returned.load(std::memory_order_acquire)) {
                co_await te::rpc::AsyncSleep(
                    server_executor,
                    std::chrono::milliseconds{5});
            }
            co_return RpcResult{
                RpcStatus::kOk,
                "payload-B:" + payload};
        }
        co_return RpcResult{RpcStatus::kOk, std::move(payload)};
    };
    if (!Check(
            server.Start(
                [&handler](RpcServer& rpc_server) {
                    (void)rpc_server.RegisterMethod(
                        kRetryMethod,
                        handler);
                }),
            "failed to start retry test server")) {
        return false;
    }

    ChannelClient client(server.Port());
    if (!Check(
            WaitUntil(
                [&client]() {
                    return client.Channel() != nullptr;
                },
                std::chrono::seconds{10}),
            "channel client did not connect")) {
        return false;
    }
    const auto channel = client.Channel();

    RetryPolicyOptions policy_options;
    policy_options.initial_backoff = std::chrono::milliseconds{5};
    policy_options.max_backoff = std::chrono::milliseconds{5};
    policy_options.jitter = 0.0;
    const RetryPolicy policy(policy_options);

    CallOptions options;
    options.timeout = std::chrono::seconds{3};
    options.idempotent = true;
    options.max_retries = 2;
    std::vector<std::uint64_t> request_ids;
    const auto result = te::coro::SyncWait(
        te::rpc::ExecuteWithRetry(
            client.Executor(),
            policy,
            options,
            [channel, &request_ids](
                CallOptions attempt_options) -> te::coro::Task<RpcResult> {
                const auto request_id = channel->NextRequestId();
                request_ids.push_back(request_id);
                if (request_ids.size() == 1) {
                    attempt_options.timeout =
                        std::chrono::milliseconds{200};
                }
                co_return co_await channel->Call(
                    kRetryMethod,
                    "request",
                    attempt_options);
            }));

    if (!Check(
            result.status == RpcStatus::kOk &&
                result.payload == "payload-B:request",
            "late payload A polluted the retry result")) {
        return false;
    }
    if (!Check(
            request_ids.size() == 2 &&
                request_ids[0] != request_ids[1] &&
                channel->PendingCount() == 0,
            "retry attempts did not allocate isolated request IDs")) {
        return false;
    }

    std::this_thread::sleep_for(std::chrono::milliseconds{50});
    return Check(
        channel->PendingCount() == 0,
        "late reply left pending state behind");
}

}  // namespace

int main() {
    using Test = bool (*)();
    const std::array<Test, 6> tests{{
        TestRetryPolicyChoicesAndBackoff,
        TestRetryPolicyValidationAndClamping,
        TestExecutionRules,
        TestTemporaryRetryPolicyLifetime,
        TestTimeoutsAndBackoffBudgets,
        TestLateReplyIsolation,
    }};
    for (const auto test : tests) {
        if (!test()) {
            return 1;
        }
    }
    return 0;
}
