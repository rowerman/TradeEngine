#include "../src/pending_call_table.h"

#include "te/coro/cancellation.h"
#include "te/coro/task.h"
#include "te/net/base/current_thread.h"
#include "te/net/event_loop.h"
#include "te/net/event_loop_thread.h"
#include "te/rpc/event_loop_executor.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <coroutine>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <functional>
#include <latch>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

static_assert(
    sizeof(std::shared_ptr<te::rpc::CallState>) <= 16,
    "pending call control blocks must fit the std::function SBO");

class Event {
public:
    void Signal() noexcept {
        const std::lock_guard lock(mu_);
        signaled_ = true;
        cv_.notify_all();
    }

    bool WaitFor(std::chrono::milliseconds timeout) noexcept {
        std::unique_lock lock(mu_);
        return cv_.wait_for(
            lock, timeout, [this]() { return signaled_; });
    }

    void Wait() noexcept {
        std::unique_lock lock(mu_);
        cv_.wait(lock, [this]() { return signaled_; });
    }

private:
    std::mutex mu_;
    std::condition_variable cv_;
    bool signaled_{false};
};

bool Check(bool condition, const char* message) {
    if (!condition) {
        std::fprintf(
            stderr, "pending_call_table_test failed: %s\n", message);
        return false;
    }
    return true;
}

void WaitFor(
    Event& event,
    const char* message,
    std::chrono::milliseconds timeout = std::chrono::seconds{10}) {
    if (!event.WaitFor(timeout)) {
        std::fprintf(
            stderr,
            "pending_call_table_test timed out: %s\n",
            message);
        std::_Exit(1);
    }
}

class TestDeadline {
public:
    explicit TestDeadline(const char* name)
        : thread_([this, name]() {
              std::unique_lock lock(mu_);
              if (!cv_.wait_for(
                      lock,
                      std::chrono::seconds{30},
                      [this]() { return finished_; })) {
                  std::fprintf(
                      stderr,
                      "pending_call_table_test timed out: %s\n",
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

void WaitForLoopExit(te::net::EventLoopThread& thread) {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds{10};
    while (thread.QueueIfRunning([]() {})) {
        if (std::chrono::steady_clock::now() >= deadline) {
            std::fprintf(
                stderr,
                "pending_call_table_test timed out waiting for loop exit\n");
            std::_Exit(1);
        }
        std::this_thread::yield();
    }
}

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
        std::suspend_never final_suspend() const noexcept { return {}; }
        void return_void() const noexcept {}
        void unhandled_exception() const noexcept { std::terminate(); }
    };

    DetachedTask(const DetachedTask&) = delete;
    DetachedTask& operator=(const DetachedTask&) = delete;

    DetachedTask(DetachedTask&& other) noexcept
        : handle_(std::exchange(other.handle_, {})) {}

    ~DetachedTask() {
        if (handle_) {
            handle_.destroy();
        }
    }

    void Start() {
        auto handle = std::exchange(handle_, {});
        handle.resume();
    }

private:
    explicit DetachedTask(std::coroutine_handle<promise_type> handle) noexcept
        : handle_(handle) {}

    std::coroutine_handle<promise_type> handle_;
};

struct Completion {
    enum class Kind {
        kNone,
        kResponse,
        kRpcError,
        kCancelled,
        kUnexpected,
    };

    Kind kind{Kind::kNone};
    te::rpc::RpcStatus status{te::rpc::RpcStatus::kInternalError};
    int resume_tid{0};
    std::atomic<int> resumes{0};
};

DetachedTask AwaitObservedCall(
    te::rpc::PendingCallTable& table,
    std::uint64_t req_id,
    std::chrono::milliseconds timeout,
    std::stop_token stop_token,
    Event& started,
    Event& finished,
    Completion& completion) {
    const auto record_resume = [&]() {
        completion.resumes.fetch_add(1, std::memory_order_relaxed);
        completion.resume_tid = te::net::current_thread::Tid();
    };

    try {
        const auto response = co_await te::rpc::AwaitCall(
            table,
            req_id,
            timeout,
            std::move(stop_token),
            [&started]() { started.Signal(); });
        completion.kind = Completion::Kind::kResponse;
        completion.status = response.status;
    } catch (const te::coro::OperationCancelled&) {
        completion.kind = Completion::Kind::kCancelled;
        completion.status = te::rpc::RpcStatus::kCancelled;
    } catch (const te::rpc::RpcError& error) {
        completion.kind = Completion::Kind::kRpcError;
        completion.status = error.status();
    } catch (...) {
        completion.kind = Completion::Kind::kUnexpected;
    }
    record_resume();
    finished.Signal();
}

int CaptureLoopTid(te::rpc::EventLoopExecutor& executor) {
    std::atomic<int> tid{0};
    Event captured;
    executor.Post([&]() {
        tid.store(
            te::net::current_thread::Tid(),
            std::memory_order_release);
        captured.Signal();
    });
    WaitFor(captured, "capture initiator loop tid");
    return tid.load(std::memory_order_acquire);
}

bool TestNormalCompletionOnBothOrigins() {
    TestDeadline deadline{"normal completion"};
    te::net::EventLoopThread thread;
    te::rpc::EventLoopExecutor executor(thread.StartLoop());
    te::rpc::PendingCallTable table(executor);
    const int loop_tid = CaptureLoopTid(executor);

    Event inline_started;
    Event inline_finished;
    Completion inline_completion;
    auto inline_task = std::make_shared<DetachedTask>(
        AwaitObservedCall(
            table,
            1,
            std::chrono::seconds{5},
            std::stop_token{},
            inline_started,
            inline_finished,
            inline_completion));
    inline_task->Start();
    WaitFor(inline_started, "inline call registration");

    std::atomic<bool> inline_completed{false};
    executor.Post([&]() {
        auto response = te::rpc::RpcResponse{};
        response.payload = "inline";
        inline_completed.store(
            table.CompleteResponse(1, std::move(response)),
            std::memory_order_release);
    });
    WaitFor(inline_finished, "inline completion");

    Event external_started;
    Event external_finished;
    Completion external_completion;
    auto external_task = std::make_shared<DetachedTask>(
        AwaitObservedCall(
            table,
            3,
            std::chrono::seconds{5},
            std::stop_token{},
            external_started,
            external_finished,
            external_completion));
    external_task->Start();
    WaitFor(external_started, "external call registration");

    std::atomic<bool> external_completed{false};
    std::thread responder([&]() {
        auto response = te::rpc::RpcResponse{};
        response.payload = "external";
        external_completed.store(
            table.CompleteResponse(3, std::move(response)),
            std::memory_order_release);
    });
    responder.join();
    WaitFor(external_finished, "external completion");

    executor.ShutdownAndQuit();
    WaitForLoopExit(thread);

    return Check(
               inline_completed.load(std::memory_order_acquire),
               "no on-loop response completion won") &&
           Check(
               inline_completion.kind == Completion::Kind::kResponse,
               "on-loop response did not complete normally") &&
           Check(
               inline_completion.resume_tid == loop_tid,
               "on-loop response resumed off the initiator thread") &&
           Check(
               external_completed.load(std::memory_order_acquire),
               "external response completion did not win") &&
           Check(
               external_completion.kind == Completion::Kind::kResponse,
               "external response did not complete normally") &&
           Check(
               external_completion.resume_tid == loop_tid,
               "external response resumed off the initiator thread") &&
           Check(
               table.Size() == 0,
               "normal completion left pending entries");
}

bool TestTimeoutFailsAndErases() {
    TestDeadline deadline{"timeout"};
    te::net::EventLoopThread thread;
    te::rpc::EventLoopExecutor executor(thread.StartLoop());
    te::rpc::PendingCallTable table(executor);
    const int loop_tid = CaptureLoopTid(executor);

    Event started;
    Event finished;
    Completion completion;
    DetachedTask task = AwaitObservedCall(
        table,
        10,
        std::chrono::milliseconds{20},
        std::stop_token{},
        started,
        finished,
        completion);
    task.Start();
    WaitFor(started, "timeout call registration");
    WaitFor(finished, "timeout completion");

    const bool late_response = table.CompleteResponse(
        10, te::rpc::RpcResponse{});

    executor.ShutdownAndQuit();
    WaitForLoopExit(thread);

    return Check(
               completion.kind == Completion::Kind::kRpcError,
               "timeout did not complete with RpcError") &&
           Check(
               completion.status == te::rpc::RpcStatus::kTimeout,
               "timeout returned the wrong status") &&
           Check(
               completion.resume_tid == loop_tid,
               "timeout resumed off the initiator thread") &&
           Check(
               completion.resumes.load(std::memory_order_acquire) == 1,
               "timeout resumed more than once") &&
           Check(!late_response, "late response won after timeout") &&
           Check(table.Size() == 0, "timeout left a pending entry");
}

bool TestAwaiterStopCancellation() {
    TestDeadline deadline{"await-call cancellation"};
    te::net::EventLoopThread thread;
    te::rpc::EventLoopExecutor executor(thread.StartLoop());
    te::rpc::PendingCallTable table(executor);
    const int loop_tid = CaptureLoopTid(executor);
    std::stop_source source;

    Event started;
    Event finished;
    Completion completion;
    DetachedTask task = AwaitObservedCall(
        table,
        20,
        std::chrono::milliseconds{80},
        source.get_token(),
        started,
        finished,
        completion);
    task.Start();
    WaitFor(started, "cancellable call registration");

    std::thread canceller([&]() { (void)source.request_stop(); });
    canceller.join();
    WaitFor(finished, "stop cancellation completion");

    const bool late_response = table.CompleteResponse(
        20, te::rpc::RpcResponse{});
    std::this_thread::sleep_for(std::chrono::milliseconds{120});

    executor.ShutdownAndQuit();
    WaitForLoopExit(thread);

    return Check(
               completion.kind == Completion::Kind::kCancelled,
               "stop callback did not produce OperationCancelled") &&
           Check(
               completion.resume_tid == loop_tid,
               "stop cancellation resumed off the initiator thread") &&
           Check(
               completion.resumes.load(std::memory_order_acquire) == 1,
               "stop cancellation resumed more than once") &&
           Check(!late_response, "response won after cancellation") &&
           Check(table.Size() == 0, "cancellation left a pending entry");
}

bool TestPreCancelledStopToken() {
    TestDeadline deadline{"pre-cancelled stop token"};
    te::net::EventLoopThread thread;
    te::rpc::EventLoopExecutor executor(thread.StartLoop());
    te::rpc::PendingCallTable table(executor);
    std::stop_source source;
    (void)source.request_stop();

    Event started;
    Event finished;
    Completion completion;
    DetachedTask task = AwaitObservedCall(
        table,
        21,
        std::chrono::seconds{5},
        source.get_token(),
        started,
        finished,
        completion);
    task.Start();
    WaitFor(finished, "pre-cancelled stop completion");

    executor.ShutdownAndQuit();
    WaitForLoopExit(thread);

    return Check(
               completion.kind == Completion::Kind::kCancelled,
               "pre-cancelled token did not throw OperationCancelled") &&
           Check(
               completion.resumes.load(
                   std::memory_order_acquire) == 1,
               "pre-cancelled call resumed more than once") &&
           Check(
               !started.WaitFor(std::chrono::milliseconds::zero()),
               "pre-cancelled call invoked start_send_fn") &&
           Check(
               table.Size() == 0,
               "pre-cancelled call allocated a pending entry");
}

struct StartSendFailure final : std::runtime_error {
    StartSendFailure() : std::runtime_error("start-send sentinel") {}
};

struct ThrowObservedResult {
    bool exact_exception{false};
    bool unexpected_exception{false};
    int resume_tid{0};
};

DetachedTask AwaitThrowingStart(
    te::rpc::PendingCallTable& table,
    std::atomic<bool>& start_called,
    Event& finished,
    ThrowObservedResult& result) {
    try {
        (void)co_await te::rpc::AwaitCall(
            table,
            22,
            std::chrono::seconds{5},
            std::stop_token{},
            [&start_called]() {
                start_called.store(
                    true, std::memory_order_release);
                throw StartSendFailure{};
            });
    } catch (const StartSendFailure& error) {
        result.exact_exception =
            std::string_view{error.what()} ==
            "start-send sentinel";
    } catch (...) {
        result.unexpected_exception = true;
    }
    result.resume_tid = te::net::current_thread::Tid();
    finished.Signal();
}

bool TestStartSendExceptionPreserved() {
    TestDeadline deadline{"start-send exception"};
    te::net::EventLoopThread thread;
    te::rpc::EventLoopExecutor executor(thread.StartLoop());
    te::rpc::PendingCallTable table(executor);
    std::atomic<bool> start_called{false};
    Event finished;
    ThrowObservedResult result;

    DetachedTask task = AwaitThrowingStart(
        table, start_called, finished, result);
    task.Start();
    WaitFor(finished, "start-send exception completion");

    executor.ShutdownAndQuit();
    WaitForLoopExit(thread);

    return Check(
               start_called.load(std::memory_order_acquire),
               "throwing start_send_fn was not invoked") &&
           Check(
               result.exact_exception,
               "caller's exact start exception was not preserved") &&
           Check(
               !result.unexpected_exception,
               "start exception was replaced") &&
           Check(
               table.Size() == 0,
               "throwing start_send_fn left a pending entry");
}

bool TestAwaitCallOnStoppedLoop() {
    TestDeadline deadline{"await-call stopped loop"};
    te::net::EventLoopThread thread;
    te::rpc::EventLoopExecutor executor(thread.StartLoop());
    te::rpc::PendingCallTable table(executor);
    executor.ShutdownAndQuit();
    WaitForLoopExit(thread);

    Event started;
    Event finished;
    Completion completion;
    DetachedTask task = AwaitObservedCall(
        table,
        23,
        std::chrono::seconds{5},
        std::stop_token{},
        started,
        finished,
        completion);
    task.Start();
    WaitFor(finished, "stopped-loop completion");

    return Check(
               completion.kind == Completion::Kind::kRpcError,
               "stopped loop did not produce RpcError") &&
           Check(
               completion.status ==
                   te::rpc::RpcStatus::kLoopStopped,
               "stopped loop returned the wrong status") &&
           Check(
               !started.WaitFor(std::chrono::milliseconds::zero()),
               "stopped loop invoked start_send_fn") &&
           Check(
               table.Size() == 0,
               "stopped-loop call left a pending entry");
}

bool TestDuplicateRequestIdStopIsolation() {
    TestDeadline deadline{"duplicate request id stop isolation"};
    te::net::EventLoopThread thread;
    te::rpc::EventLoopExecutor executor(thread.StartLoop());
    te::rpc::PendingCallTable table(executor);

    Event first_started;
    Event first_finished;
    Completion first_completion;
    DetachedTask first = AwaitObservedCall(
        table,
        24,
        std::chrono::seconds{5},
        std::stop_token{},
        first_started,
        first_finished,
        first_completion);
    first.Start();
    WaitFor(first_started, "first duplicate-id call registration");

    std::stop_source second_source;
    te::rpc::PendingCallAwaiter second = te::rpc::AwaitCall(
        table,
        24,
        std::chrono::seconds{5},
        second_source.get_token(),
        [] {});
    const bool second_suspended =
        second.await_suspend(std::coroutine_handle<>{});
    (void)second_source.request_stop();

    bool duplicate_rejected = false;
    try {
        (void)second.await_resume();
    } catch (const te::rpc::RpcError& error) {
        duplicate_rejected =
            error.status() ==
            te::rpc::RpcStatus::kInternalError;
    }
    const bool first_still_pending = table.Size() == 1;

    std::atomic<bool> completed{false};
    executor.Post([&]() {
        completed.store(
            table.CompleteResponse(
                24, te::rpc::RpcResponse{}),
            std::memory_order_release);
    });
    WaitFor(first_finished, "isolated first call completion");

    executor.ShutdownAndQuit();
    WaitForLoopExit(thread);

    return Check(
               !second_suspended,
               "duplicate registration suspended") &&
           Check(
               duplicate_rejected,
               "duplicate registration failed with the wrong status") &&
           Check(
               first_still_pending,
               "second stop token cancelled the first active call") &&
           Check(
               completed.load(std::memory_order_acquire),
               "first call could not complete after second stop") &&
           Check(
               first_completion.kind ==
                   Completion::Kind::kResponse,
               "first call did not complete with its response") &&
           Check(
               table.Size() == 0,
               "duplicate isolation left pending entries");
}

bool TestFailAll() {
    TestDeadline deadline{"fail all"};
    te::net::EventLoopThread thread;
    te::rpc::EventLoopExecutor executor(thread.StartLoop());
    te::rpc::PendingCallTable table(executor);
    const int loop_tid = CaptureLoopTid(executor);
    constexpr std::size_t kCount = 24;

    std::vector<Completion> completions(kCount);
    std::vector<Event> started(kCount);
    std::vector<Event> finished(kCount);
    for (std::size_t index = 0; index < kCount; ++index) {
        DetachedTask task = AwaitObservedCall(
            table,
            index + 100,
            std::chrono::seconds{5},
            std::stop_token{},
            started[index],
            finished[index],
            completions[index]);
        task.Start();
        WaitFor(started[index], "FailAll registration");
    }

    const bool has_expected_size = table.Size() == kCount;
    const std::size_t failed =
        table.FailAll(te::rpc::RpcStatus::kConnectionClosed);

    bool all_failed = true;
    for (std::size_t index = 0; index < kCount; ++index) {
        WaitFor(finished[index], "FailAll completion");
        all_failed =
            all_failed &&
            completions[index].kind == Completion::Kind::kRpcError &&
            completions[index].status ==
                te::rpc::RpcStatus::kConnectionClosed &&
            completions[index].resume_tid == loop_tid &&
            completions[index].resumes.load(
                std::memory_order_acquire) == 1;
    }

    const bool late_error =
        table.CompleteError(100, te::rpc::RpcStatus::kTimeout);
    const bool late_response =
        table.CompleteResponse(100, te::rpc::RpcResponse{});
    const std::size_t second_failure =
        table.FailAll(te::rpc::RpcStatus::kConnectionClosed);
    const auto direct_call = table.Register(
        1000, te::coro::Callback<te::rpc::RpcResponse>{},
        std::chrono::milliseconds::zero());
    const auto duplicate_call = table.Register(
        1000,
        te::coro::Callback<te::rpc::RpcResponse>{},
        std::chrono::milliseconds::zero());
    const bool duplicate_rejected = !duplicate_call;
    const bool direct_cancelled = table.Cancel(1000);

    executor.ShutdownAndQuit();
    WaitForLoopExit(thread);

    return Check(has_expected_size, "registered calls had wrong size") &&
           Check(
               failed == kCount,
               "FailAll did not claim every pending call") &&
           Check(all_failed, "FailAll completed a call incorrectly") &&
           Check(!late_error && !late_response, "late completion won") &&
           Check(
               second_failure == 0,
               "second FailAll found completed calls") &&
           Check(
               direct_call && duplicate_rejected,
               "duplicate registration was not rejected") &&
           Check(
               direct_cancelled,
               "directly registered call was not cancelled") &&
           Check(table.Size() == 0, "FailAll left pending entries");
}

bool TestTryPostDropFallback() {
    TestDeadline deadline{"TryPost drop"};
    te::net::EventLoopThread thread;
    te::net::EventLoop* loop = thread.StartLoop();
    te::rpc::EventLoopExecutor executor(loop);
    te::rpc::PendingCallTable table(executor);
    const int loop_tid = CaptureLoopTid(executor);

    Event started;
    Event finished;
    Completion completion;
    DetachedTask task = AwaitObservedCall(
        table,
        30,
        std::chrono::milliseconds::zero(),
        std::stop_token{},
        started,
        finished,
        completion);
    task.Start();
    WaitFor(started, "drop-fallback registration");

    Event loop_blocked;
    Event release_loop;
    executor.Post([&]() {
        loop_blocked.Signal();
        release_loop.Wait();
        loop->Quit();
    });
    WaitFor(loop_blocked, "loop blocker");

    auto response = te::rpc::RpcResponse{};
    response.payload = "queued-before-destruction";
    const bool accepted =
        table.CompleteResponse(30, std::move(response));
    release_loop.Signal();
    WaitFor(finished, "queued completion drop fallback");
    WaitForLoopExit(thread);
    executor.Invalidate();

    return Check(accepted, "TryPost rejected a still-live loop") &&
           Check(
               completion.kind == Completion::Kind::kRpcError,
               "dropped completion did not produce RpcError") &&
           Check(
               completion.status == te::rpc::RpcStatus::kLoopStopped,
               "dropped completion did not report kLoopStopped") &&
           Check(
               completion.resume_tid == loop_tid,
               "drop fallback resumed off the initiator thread") &&
           Check(
               completion.resumes.load(std::memory_order_acquire) == 1,
               "drop fallback resumed more than once") &&
           Check(table.Size() == 0, "dropped completion left an entry");
}

bool TestEventLoopDestructionCancelsTimers() {
    TestDeadline deadline{"event-loop timer destruction"};
    auto thread = std::make_unique<
        te::net::EventLoopThread>();
    te::net::EventLoop* loop = thread->StartLoop();
    auto executor = std::make_unique<
        te::rpc::EventLoopExecutor>(loop);
    auto table = std::make_unique<
        te::rpc::PendingCallTable>(*executor);

    Event started;
    Event finished;
    Completion completion;
    DetachedTask task = AwaitObservedCall(
        *table,
        31,
        std::chrono::seconds{30},
        std::stop_token{},
        started,
        finished,
        completion);
    task.Start();
    WaitFor(started, "unfired-timer registration");

    executor->Invalidate();
    thread.reset();
    WaitFor(finished, "unfired-timer loop destruction");

    const bool torn_down = table->Size() == 0;
    table.reset();
    executor.reset();

    return Check(
               completion.kind == Completion::Kind::kRpcError,
               "timer destruction did not produce RpcError") &&
           Check(
               completion.status ==
                   te::rpc::RpcStatus::kLoopStopped,
               "timer destruction returned the wrong status") &&
           Check(
               completion.resumes.load(
                   std::memory_order_acquire) == 1,
               "timer destruction resumed more than once") &&
           Check(
               torn_down,
               "unfired timer left a pending entry");
}

enum class StressOutcome {
    kNone,
    kResponse,
    kCancelled,
    kTimeout,
    kConnectionClosed,
    kLoopStopped,
    kOther,
};

struct StressResult {
    std::atomic<int> completions{0};
    StressOutcome outcome{StressOutcome::kNone};
    int resume_tid{0};
};

DetachedTask RunStressCall(
    te::rpc::PendingCallTable& table,
    std::uint64_t req_id,
    std::chrono::milliseconds timeout,
    std::stop_token stop_token,
    StressResult& result,
    std::atomic<std::size_t>& completed_count,
    std::size_t expected_count,
    Event& all_complete) {
    try {
        const auto response = co_await te::rpc::AwaitCall(
            table, req_id, timeout, std::move(stop_token));
        result.outcome = response.status ==
                                 te::rpc::RpcStatus::kOk
                             ? StressOutcome::kResponse
                             : StressOutcome::kOther;
    } catch (const te::coro::OperationCancelled&) {
        result.outcome = StressOutcome::kCancelled;
    } catch (const te::rpc::RpcError& error) {
        switch (error.status()) {
            case te::rpc::RpcStatus::kTimeout:
                result.outcome = StressOutcome::kTimeout;
                break;
            case te::rpc::RpcStatus::kConnectionClosed:
                result.outcome =
                    StressOutcome::kConnectionClosed;
                break;
            case te::rpc::RpcStatus::kLoopStopped:
                result.outcome = StressOutcome::kLoopStopped;
                break;
            default:
                result.outcome = StressOutcome::kOther;
                break;
        }
    } catch (...) {
        result.outcome = StressOutcome::kOther;
    }
    result.resume_tid = te::net::current_thread::Tid();
    result.completions.fetch_add(
        1, std::memory_order_release);
    if (completed_count.fetch_add(
            1, std::memory_order_acq_rel) + 1 ==
        expected_count) {
        all_complete.Signal();
    }
}

bool TestFiveWayRace() {
    TestDeadline deadline{"five-way race"};
    auto thread = std::make_unique<
        te::net::EventLoopThread>();
    te::net::EventLoop* loop = thread->StartLoop();
    auto executor = std::make_unique<
        te::rpc::EventLoopExecutor>(loop);
    auto table = std::make_unique<
        te::rpc::PendingCallTable>(*executor);
    const int loop_tid = CaptureLoopTid(*executor);
    constexpr std::size_t kTimeoutCount = 8;
    constexpr std::size_t kCallCount = 2000;
    constexpr std::size_t kShutdownCount = 16;
    constexpr std::size_t kExpectedCount =
        kCallCount + kShutdownCount;

    std::vector<StressResult> results(kExpectedCount);
    std::vector<std::stop_source> stop_sources(kExpectedCount);
    std::atomic<std::size_t> completed{0};
    Event all_complete;

    for (std::size_t index = 0; index < kCallCount; ++index) {
        const auto timeout =
            index < kTimeoutCount
                ? std::chrono::milliseconds{50}
                : std::chrono::seconds{30};
        DetachedTask task = RunStressCall(
            *table,
            index + 10000,
            timeout,
            stop_sources[index].get_token(),
            results[index],
            completed,
            kExpectedCount,
            all_complete);
        task.Start();
    }
    const bool setup_had_pending =
        table->Size() >= kCallCount - kTimeoutCount;

    const auto timeout_deadline =
        std::chrono::steady_clock::now() +
        std::chrono::seconds{10};
    std::size_t timeouts_finished = 0;
    while (timeouts_finished < kTimeoutCount &&
           std::chrono::steady_clock::now() <
               timeout_deadline) {
        timeouts_finished = 0;
        for (std::size_t index = 0;
             index < kTimeoutCount;
             ++index) {
            if (results[index].completions.load(
                    std::memory_order_acquire) == 1) {
                ++timeouts_finished;
            }
        }
        if (timeouts_finished < kTimeoutCount) {
            std::this_thread::yield();
        }
    }

    std::latch race_start{4};
    std::thread responder([&]() {
        race_start.arrive_and_wait();
        for (std::size_t index = kTimeoutCount;
             index < kCallCount;
             ++index) {
            if ((index - kTimeoutCount) % 4 != 0) {
                continue;
            }
            auto response = te::rpc::RpcResponse{};
            response.payload = "response";
            (void)table->CompleteResponse(
                index + 10000, std::move(response));
        }
    });
    std::thread canceller([&]() {
        race_start.arrive_and_wait();
        for (std::size_t index = kTimeoutCount;
             index < kCallCount;
             ++index) {
            if ((index - kTimeoutCount) % 4 == 1) {
                (void)table->Cancel(index + 10000);
            }
        }
    });
    std::thread stop_canceller([&]() {
        race_start.arrive_and_wait();
        for (std::size_t index = kTimeoutCount;
             index < kCallCount;
             ++index) {
            if ((index - kTimeoutCount) % 4 == 2) {
                (void)stop_sources[index].request_stop();
            }
        }
    });

    race_start.arrive_and_wait();
    responder.join();
    canceller.join();
    stop_canceller.join();

    const std::size_t failed = table->FailAll(
        te::rpc::RpcStatus::kConnectionClosed);
    for (std::size_t index = 0;
         index < kShutdownCount;
         ++index) {
        const std::size_t result_index =
            kCallCount + index;
        DetachedTask task = RunStressCall(
            *table,
            result_index + 10000,
            std::chrono::seconds{30},
            stop_sources[result_index].get_token(),
            results[result_index],
            completed,
            kExpectedCount,
            all_complete);
        task.Start();
    }
    const bool shutdown_calls_pending =
        table->Size() == kShutdownCount;

    executor->ShutdownAndQuit();
    WaitForLoopExit(*thread);
    thread.reset();
    WaitFor(
        all_complete,
        "race completion",
        std::chrono::seconds{20});

    bool every_call_once = true;
    bool every_resume_on_loop = true;
    std::size_t responses = 0;
    std::size_t table_cancellations = 0;
    std::size_t stop_token_cancellations = 0;
    std::size_t timeouts = 0;
    std::size_t connection_closes = 0;
    std::size_t loop_stops = 0;
    for (const auto& result : results) {
        const int count = result.completions.load(
            std::memory_order_acquire);
        every_call_once =
            every_call_once && count == 1;
        if (count == 1) {
            every_resume_on_loop =
                every_resume_on_loop &&
                result.resume_tid == loop_tid;
        }
        switch (result.outcome) {
            case StressOutcome::kResponse:
                ++responses;
                break;
            case StressOutcome::kCancelled:
                break;
            case StressOutcome::kTimeout:
                ++timeouts;
                break;
            case StressOutcome::kConnectionClosed:
                ++connection_closes;
                break;
            case StressOutcome::kLoopStopped:
                ++loop_stops;
                break;
            case StressOutcome::kNone:
            case StressOutcome::kOther:
                break;
        }
    }
    for (std::size_t index = kTimeoutCount;
         index < kCallCount;
         ++index) {
        if (results[index].outcome !=
            StressOutcome::kCancelled) {
            continue;
        }
        if ((index - kTimeoutCount) % 4 == 1) {
            ++table_cancellations;
        } else if ((index - kTimeoutCount) % 4 == 2) {
            ++stop_token_cancellations;
        }
    }
    const bool table_empty = table->Size() == 0;
    table.reset();
    executor.reset();

    return Check(
               setup_had_pending,
               "race setup lost completed long-timeout calls") &&
           Check(
               timeouts_finished == kTimeoutCount,
               "not every short timeout fired") &&
           Check(
               failed > 0,
               "FailAll did not complete any race calls") &&
           Check(
               shutdown_calls_pending,
               "shutdown race calls did not register") &&
           Check(
               completed.load(std::memory_order_acquire) ==
                   kExpectedCount,
               "not every race call completed") &&
           Check(
               every_call_once,
               "a race call completed zero or multiple times") &&
           Check(
               every_resume_on_loop,
               "a race call resumed off the initiator thread") &&
           Check(
               responses > 0,
               "response completion did not participate") &&
           Check(
               table_cancellations > 0,
               "table cancellation did not participate") &&
           Check(
               stop_token_cancellations > 0,
               "stop-token cancellation did not participate") &&
           Check(
               timeouts > 0,
               "timeout completion did not participate") &&
           Check(
               connection_closes > 0,
               "FailAll completion did not participate") &&
           Check(
               loop_stops > 0,
               "loop shutdown completion did not participate") &&
           Check(table_empty, "race left pending entries");
}

}  // namespace

int main() {
    const std::array<std::pair<const char*, bool (*)()>, 11> tests{{
        {"NormalCompletionOnBothOrigins",
         TestNormalCompletionOnBothOrigins},
        {"TimeoutFailsAndErases", TestTimeoutFailsAndErases},
        {"AwaiterStopCancellation", TestAwaiterStopCancellation},
        {"PreCancelledStopToken", TestPreCancelledStopToken},
        {"StartSendExceptionPreserved",
         TestStartSendExceptionPreserved},
        {"AwaitCallOnStoppedLoop", TestAwaitCallOnStoppedLoop},
        {"DuplicateRequestIdStopIsolation",
         TestDuplicateRequestIdStopIsolation},
        {"FailAll", TestFailAll},
        {"TryPostDropFallback", TestTryPostDropFallback},
        {"EventLoopDestructionCancelsTimers",
         TestEventLoopDestructionCancelsTimers},
        {"FiveWayRace", TestFiveWayRace},
    }};

    for (const auto& [name, test] : tests) {
        if (!test()) {
            std::fprintf(stderr, "failed test: %s\n", name);
            return EXIT_FAILURE;
        }
    }
    return EXIT_SUCCESS;
}

