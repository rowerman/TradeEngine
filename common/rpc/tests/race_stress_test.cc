#include "../src/pending_call_table.h"

#include "te/coro/cancellation.h"
#include "te/net/event_loop.h"
#include "te/net/event_loop_thread.h"
#include "te/rpc/event_loop_executor.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <chrono>
#include <condition_variable>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <limits>
#include <mutex>
#include <stop_token>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;

constexpr std::size_t kWorkerCount = 4;
constexpr std::size_t kMixedEpochs = 5;
constexpr std::size_t kCallsPerWorker = 4000;
constexpr std::size_t kMixedOperations =
    kWorkerCount * kCallsPerWorker * kMixedEpochs;
constexpr std::size_t kLoopExitRounds = 10;
constexpr std::size_t kLoopCallsPerWorker = 500;
constexpr std::size_t kLoopExitOperations =
    kWorkerCount * kLoopCallsPerWorker * kLoopExitRounds;
constexpr std::size_t kTotalOperations =
    kMixedOperations + kLoopExitOperations;

static_assert(kMixedOperations == 80000);
static_assert(kLoopExitOperations == 20000);
static_assert(kTotalOperations == 100000);

class Watchdog final {
public:
    explicit Watchdog(std::chrono::seconds limit)
        : thread_([this, limit]() {
              std::unique_lock lock(mu_);
              if (!cv_.wait_for(
                      lock, limit, [this]() { return finished_; })) {
                  std::fprintf(
                      stderr,
                      "te_rpc_race_stress_test timed out after %llds\n",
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

class Event final {
public:
    void Signal() noexcept {
        signaled_.store(true, std::memory_order_release);
    }

    void Wait() noexcept {
        const auto deadline = std::chrono::steady_clock::now() + 120s;
        while (!signaled_.load(std::memory_order_acquire)) {
            if (std::chrono::steady_clock::now() >= deadline) {
                std::fprintf(
                    stderr,
                    "te_rpc_race_stress_test timed out: "
                    "waiting for completions\n");
                std::_Exit(EXIT_FAILURE);
            }
            std::this_thread::yield();
        }
    }

private:
    std::atomic<bool> signaled_{false};
};

template <typename Predicate>
void WaitUntil(Predicate predicate, const char* message) {
    const auto deadline = std::chrono::steady_clock::now() + 120s;
    while (!predicate()) {
        if (std::chrono::steady_clock::now() >= deadline) {
            std::fprintf(
                stderr,
                "te_rpc_race_stress_test timed out: %s\n",
                message);
            std::_Exit(EXIT_FAILURE);
        }
        std::this_thread::yield();
    }
}

void WaitForLoopExit(te::net::EventLoopThread& thread) {
    const auto deadline = std::chrono::steady_clock::now() + 120s;
    while (thread.QueueIfRunning([] {})) {
        if (std::chrono::steady_clock::now() >= deadline) {
            std::fprintf(
                stderr,
                "te_rpc_race_stress_test timed out: "
                "waiting for EventLoop exit\n");
            std::_Exit(EXIT_FAILURE);
        }
        std::this_thread::sleep_for(1ms);
    }
}

class XorShift64 final {
public:
    using result_type = std::uint64_t;

    explicit XorShift64(std::uint64_t seed) noexcept : state_(seed) {}

    static constexpr result_type min() noexcept { return 0; }
    static constexpr result_type max() noexcept {
        return std::numeric_limits<result_type>::max();
    }

    result_type operator()() noexcept { return Next(); }

    std::uint64_t Next() noexcept {
        auto value = state_;
        value ^= value >> 12;
        value ^= value << 25;
        value ^= value >> 27;
        state_ = value;
        return value * 0x2545f4914f6cdd1dULL;
    }

    template <typename Value, std::size_t Size>
    void Shuffle(std::array<Value, Size>& values) noexcept {
        for (std::size_t index = values.size(); index > 1; --index) {
            std::swap(
                values[index - 1],
                values[Next() % index]);
        }
    }

private:
    std::uint64_t state_;
};

enum class Scenario {
    kReplyOnly,
    kTimeoutOnly,
    kCancelOnly,
    kReplyTimeout,
    kReplyCancel,
    kCancelClose,
    kCloseOnly,
    kFiveWay,
    kLoopWait,
};

struct Observation final {
    Scenario scenario{Scenario::kFiveWay};
    te::rpc::PendingCallTable* table{nullptr};
    std::uint64_t request_id{0};
    std::chrono::milliseconds timeout{0};
    bool has_stop_token{false};
    std::stop_source stop_source;
    std::atomic<int> completions{0};
    te::rpc::RpcStatus status{te::rpc::RpcStatus::kInternalError};
    bool valid_response_payload{false};
};

bool IsStable(Scenario scenario) noexcept {
    return scenario == Scenario::kReplyOnly ||
           scenario == Scenario::kTimeoutOnly ||
           scenario == Scenario::kCancelOnly;
}

bool IsStopScenario(Scenario scenario) noexcept {
    return scenario == Scenario::kCancelOnly ||
           scenario == Scenario::kReplyCancel ||
           scenario == Scenario::kCancelClose ||
           scenario == Scenario::kFiveWay;
}

bool UsesRaceTable(Scenario scenario) noexcept {
    return scenario == Scenario::kCancelClose ||
           scenario == Scenario::kCloseOnly ||
           scenario == Scenario::kFiveWay;
}

class ObservedTask final {
public:
    struct promise_type {
        ObservedTask get_return_object() noexcept {
            return ObservedTask{
                std::coroutine_handle<promise_type>::from_promise(*this)};
        }

        std::suspend_always initial_suspend() const noexcept { return {}; }
        std::suspend_never final_suspend() const noexcept { return {}; }
        void return_void() const noexcept {}
        void unhandled_exception() const noexcept { std::terminate(); }
    };

    ObservedTask(const ObservedTask&) = delete;
    ObservedTask& operator=(const ObservedTask&) = delete;

    ObservedTask(ObservedTask&& other) noexcept
        : handle_(std::exchange(other.handle_, {})) {}

    ~ObservedTask() {
        if (handle_) {
            handle_.destroy();
        }
    }

    void Start() {
        auto handle = std::exchange(handle_, {});
        handle.resume();
    }

private:
    explicit ObservedTask(
        std::coroutine_handle<promise_type> handle) noexcept
        : handle_(handle) {}

    std::coroutine_handle<promise_type> handle_;
};

ObservedTask ObserveCall(
    te::rpc::PendingCallTable& table,
    Observation& observation,
    std::atomic<std::size_t>& completed,
    std::size_t expected,
    Event& all_complete,
    std::atomic<std::size_t>& stable_completed) {
    try {
        const auto stop_token = observation.has_stop_token
                                    ? observation.stop_source.get_token()
                                    : std::stop_token{};
        const auto response = co_await te::rpc::AwaitCall(
            table,
            observation.request_id,
            observation.timeout,
            stop_token);
        observation.status = response.status;
        observation.valid_response_payload =
            response.payload == "reply";
    } catch (const te::coro::OperationCancelled&) {
        observation.status = te::rpc::RpcStatus::kCancelled;
    } catch (const te::rpc::RpcError& error) {
        observation.status = error.status();
    } catch (...) {
        observation.status = te::rpc::RpcStatus::kInternalError;
    }

    (void)observation.completions.fetch_add(
        1, std::memory_order_release);
    if (IsStable(observation.scenario)) {
        (void)stable_completed.fetch_add(
            1, std::memory_order_acq_rel);
    }
    if (completed.fetch_add(1, std::memory_order_acq_rel) + 1 ==
        expected) {
        all_complete.Signal();
    }
}

enum class ActionKind {
    kReply,
    kStop,
};

struct Action final {
    ActionKind kind;
    Observation* observation;
};

using ActionRows =
    std::array<
        std::array<std::vector<Action>, kWorkerCount>,
        kWorkerCount>;

void AddReplyAction(
    ActionRows& rows,
    std::size_t owner,
    Observation& observation) {
    const auto target = (owner + 1) % kWorkerCount;
    rows[owner][target].push_back(
        Action{ActionKind::kReply, &observation});
}

void AddStopAction(
    ActionRows& rows,
    std::size_t owner,
    Observation& observation) {
    const auto target = (owner + 2) % kWorkerCount;
    rows[owner][target].push_back(
        Action{ActionKind::kStop, &observation});
}

std::vector<Action> CollectActions(
    const ActionRows& rows,
    std::size_t target,
    XorShift64& random) {
    std::vector<Action> actions;
    for (const auto& owner : rows) {
        actions.insert(
            actions.end(),
            owner[target].begin(),
            owner[target].end());
    }
    std::shuffle(actions.begin(), actions.end(), random);
    return actions;
}

void ExecuteActions(
    const std::vector<Action>& actions) {
    for (const auto& action : actions) {
        if (action.kind == ActionKind::kStop) {
            (void)action.observation->stop_source.request_stop();
            continue;
        }
        te::rpc::RpcResponse response;
        response.payload = "reply";
        (void)action.observation->table->CompleteResponse(
            action.observation->request_id, std::move(response));
    }
}

void ConfigureObservation(
    Observation& observation,
    Scenario scenario,
    std::uint64_t request_id,
    XorShift64& random,
    bool loop_phase) {
    observation.scenario = scenario;
    observation.request_id = request_id;
    observation.has_stop_token = IsStopScenario(scenario);

    switch (scenario) {
        case Scenario::kTimeoutOnly:
            observation.timeout = 1ms;
            break;
        case Scenario::kReplyTimeout:
            observation.timeout =
                loop_phase
                    ? 50ms
                    : std::chrono::milliseconds{
                          1 + static_cast<long long>(random.Next() % 3)};
            break;
        case Scenario::kFiveWay:
            observation.timeout = std::chrono::milliseconds{
                1 + static_cast<long long>(random.Next() % 2)};
            break;
        case Scenario::kLoopWait:
            observation.timeout = 30s;
            break;
        case Scenario::kReplyOnly:
        case Scenario::kCancelOnly:
        case Scenario::kReplyCancel:
        case Scenario::kCancelClose:
        case Scenario::kCloseOnly:
            observation.timeout = 0ms;
            break;
    }
}

std::array<Scenario, 8> BuildScenarioCycle(
    XorShift64& random) noexcept {
    std::array<Scenario, 8> scenarios{
        Scenario::kReplyOnly,
        Scenario::kTimeoutOnly,
        Scenario::kCancelOnly,
        Scenario::kReplyTimeout,
        Scenario::kReplyCancel,
        Scenario::kCancelClose,
        Scenario::kCloseOnly,
        Scenario::kFiveWay,
    };
    random.Shuffle(scenarios);
    return scenarios;
}

std::uint64_t SeedFor(std::size_t worker) noexcept {
    constexpr std::array<std::uint64_t, kWorkerCount> seeds{
        0xd1b54a32d192ed03ULL,
        0x94d049bb133111ebULL,
        0x369dea0f31a53f85ULL,
        0xdb4f0b9175ae2165ULL,
    };
    return seeds[worker];
}

struct OutcomeCounts final {
    std::size_t ok{0};
    std::size_t timeout{0};
    std::size_t cancelled{0};
    std::size_t connection_closed{0};
    std::size_t loop_stopped{0};
    std::size_t invalid{0};
};

struct Counts final {
    OutcomeCounts all;
    OutcomeCounts five_way;
};

void RecordStatus(
    te::rpc::RpcStatus status,
    OutcomeCounts& counts) noexcept {
    switch (status) {
        case te::rpc::RpcStatus::kOk:
            ++counts.ok;
            break;
        case te::rpc::RpcStatus::kTimeout:
            ++counts.timeout;
            break;
        case te::rpc::RpcStatus::kCancelled:
            ++counts.cancelled;
            break;
        case te::rpc::RpcStatus::kConnectionClosed:
            ++counts.connection_closed;
            break;
        case te::rpc::RpcStatus::kLoopStopped:
            ++counts.loop_stopped;
            break;
        default:
            ++counts.invalid;
            break;
    }
}

void ValidateObservation(
    const Observation& observation,
    bool loop_phase,
    Counts& counts) {
    const auto status = observation.status;
    bool expected = false;
    switch (observation.scenario) {
        case Scenario::kReplyOnly:
            expected = status == te::rpc::RpcStatus::kOk;
            break;
        case Scenario::kTimeoutOnly:
            expected = status == te::rpc::RpcStatus::kTimeout;
            break;
        case Scenario::kCancelOnly:
            expected = status == te::rpc::RpcStatus::kCancelled;
            break;
        case Scenario::kReplyTimeout:
            expected = status == te::rpc::RpcStatus::kOk ||
                       status == te::rpc::RpcStatus::kTimeout;
            break;
        case Scenario::kReplyCancel:
            expected = status == te::rpc::RpcStatus::kOk ||
                       status == te::rpc::RpcStatus::kCancelled;
            break;
        case Scenario::kCancelClose:
            expected = status == te::rpc::RpcStatus::kCancelled ||
                       status ==
                           te::rpc::RpcStatus::kConnectionClosed;
            break;
        case Scenario::kCloseOnly:
            expected =
                status == te::rpc::RpcStatus::kConnectionClosed;
            break;
        case Scenario::kFiveWay:
            expected =
                status == te::rpc::RpcStatus::kOk ||
                status == te::rpc::RpcStatus::kTimeout ||
                status == te::rpc::RpcStatus::kCancelled ||
                status ==
                    te::rpc::RpcStatus::kConnectionClosed ||
                (loop_phase &&
                 status == te::rpc::RpcStatus::kLoopStopped);
            break;
        case Scenario::kLoopWait:
            expected =
                status == te::rpc::RpcStatus::kLoopStopped;
            break;
    }

    if (status == te::rpc::RpcStatus::kOk) {
        expected = expected &&
                   observation.valid_response_payload;
    }
    if (observation.completions.load(
            std::memory_order_acquire) != 1 ||
        !expected) {
        ++counts.all.invalid;
        if (observation.scenario == Scenario::kFiveWay) {
            ++counts.five_way.invalid;
        }
        return;
    }

    RecordStatus(status, counts.all);
    if (observation.scenario == Scenario::kFiveWay) {
        RecordStatus(status, counts.five_way);
    }
}

void RunMixedEpoch(
    te::rpc::PendingCallTable& table,
    te::rpc::PendingCallTable& race_table,
    std::size_t epoch,
    std::array<XorShift64, kWorkerCount>& random,
    Counts& counts) {
    constexpr std::size_t kEpochCalls =
        kWorkerCount * kCallsPerWorker;
    std::vector<Observation> observations(kEpochCalls);
    std::atomic<std::size_t> completed{0};
    std::atomic<std::size_t> stable_completed{0};
    Event all_complete;
    std::barrier registered{kWorkerCount + 1};
    ActionRows main_actions;
    ActionRows final_actions;

    for (std::size_t worker = 0; worker < kWorkerCount; ++worker) {
        auto& local_random = random[worker];
        const auto cycle = BuildScenarioCycle(local_random);
        const auto begin = worker * kCallsPerWorker;
        for (std::size_t local = 0;
             local < kCallsPerWorker;
             ++local) {
            auto& observation = observations[begin + local];
            const auto scenario =
                local < cycle.size()
                    ? cycle[local]
                    : static_cast<Scenario>(
                          local_random.Next() % 8);
            const std::uint64_t request_id =
                static_cast<std::uint64_t>(
                    epoch * kEpochCalls + begin + local + 1);
            ConfigureObservation(
                observation,
                scenario,
                request_id,
                local_random,
                false);
            observation.table =
                UsesRaceTable(scenario)
                    ? &race_table
                    : &table;

            if (scenario == Scenario::kReplyOnly ||
                scenario == Scenario::kReplyTimeout ||
                scenario == Scenario::kReplyCancel) {
                AddReplyAction(
                    main_actions, worker, observation);
            }
            if (scenario == Scenario::kCancelOnly ||
                scenario == Scenario::kReplyCancel) {
                AddStopAction(
                    main_actions, worker, observation);
            }
            if (scenario == Scenario::kCancelClose ||
                scenario == Scenario::kFiveWay) {
                AddStopAction(
                    final_actions, worker, observation);
            }
            if (scenario == Scenario::kFiveWay) {
                AddReplyAction(
                    final_actions, worker, observation);
            }
        }
    }

    const auto stable_expected = static_cast<std::size_t>(
        std::count_if(
            observations.begin(),
            observations.end(),
            [](const Observation& observation) {
                return IsStable(observation.scenario);
            }));

    std::jthread disconnect([&]() {
        registered.arrive_and_wait();
        (void)race_table.FailAll(
            te::rpc::RpcStatus::kConnectionClosed);
    });

    std::array<std::jthread, kWorkerCount> workers;
    for (std::size_t worker = 0; worker < kWorkerCount; ++worker) {
        workers[worker] = std::jthread([&, worker]() {
            auto& local_random = random[worker];
            const auto begin = worker * kCallsPerWorker;
            for (std::size_t local = 0;
                 local < kCallsPerWorker;
                 ++local) {
                auto& observation = observations[begin + local];
                ObservedTask task = ObserveCall(
                    *observation.table,
                    observation,
                    completed,
                    kEpochCalls,
                    all_complete,
                    stable_completed);
                task.Start();
            }

            const auto main =
                CollectActions(main_actions, worker, local_random);
            const auto final =
                CollectActions(final_actions, worker, local_random);
            registered.arrive_and_wait();
            ExecuteActions(final);
            ExecuteActions(main);
            WaitUntil(
                [&]() {
                    return stable_completed.load(
                               std::memory_order_acquire) >=
                           stable_expected;
                },
                "stable completion delivery");
        });
    }

    for (auto& worker : workers) {
        worker.join();
    }
    disconnect.join();
    all_complete.Wait();
    if (table.Size() != 0 || race_table.Size() != 0) {
        std::fprintf(
            stderr,
            "te_rpc_race_stress_test left pending mixed calls\n");
        std::_Exit(EXIT_FAILURE);
    }
    for (const auto& observation : observations) {
        ValidateObservation(observation, false, counts);
    }
}

void RunMixedPhase(Counts& counts) {
    te::net::EventLoopThread loop_thread;
    te::rpc::EventLoopExecutor executor(loop_thread.StartLoop());
    te::rpc::PendingCallTable table(executor);
    te::rpc::PendingCallTable race_table(executor);
    std::array<XorShift64, kWorkerCount> random{
        XorShift64{SeedFor(0)},
        XorShift64{SeedFor(1)},
        XorShift64{SeedFor(2)},
        XorShift64{SeedFor(3)},
    };

    for (std::size_t epoch = 0; epoch < kMixedEpochs; ++epoch) {
        RunMixedEpoch(
            table, race_table, epoch, random, counts);
    }

    executor.ShutdownAndQuit();
    WaitForLoopExit(loop_thread);
}

void RunLoopExitRound(
    std::size_t round,
    std::array<XorShift64, kWorkerCount>& random,
    Counts& counts) {
    constexpr std::size_t kRoundCalls =
        kWorkerCount * kLoopCallsPerWorker;
    auto loop_thread =
        std::make_unique<te::net::EventLoopThread>();
    auto executor = std::make_unique<te::rpc::EventLoopExecutor>(
        loop_thread->StartLoop());
    auto race_table =
        std::make_unique<te::rpc::PendingCallTable>(*executor);
    auto exit_table =
        std::make_unique<te::rpc::PendingCallTable>(*executor);

    std::vector<Observation> observations(kRoundCalls);
    std::atomic<std::size_t> completed{0};
    std::atomic<std::size_t> unused_stable_completed{0};
    Event all_complete;
    std::barrier registered{kWorkerCount + 1};
    std::barrier race_start{kWorkerCount + 2};
    ActionRows actions;

    std::jthread disconnect([&]() {
        race_start.arrive_and_wait();
        (void)race_table->FailAll(
            te::rpc::RpcStatus::kConnectionClosed);
    });

    std::array<std::jthread, kWorkerCount> workers;
    for (std::size_t worker = 0; worker < kWorkerCount; ++worker) {
        workers[worker] = std::jthread([&, worker]() {
            auto& local_random = random[worker];
            const auto begin = worker * kLoopCallsPerWorker;
            for (std::size_t local = 0;
                 local < kLoopCallsPerWorker;
                 ++local) {
                auto& observation = observations[begin + local];
                const auto scenario =
                    local % 2 == 0 || local_random.Next() % 3 == 0
                        ? Scenario::kFiveWay
                        : Scenario::kLoopWait;
                const std::uint64_t request_id =
                    static_cast<std::uint64_t>(
                        round * kRoundCalls + begin + local + 1);
                ConfigureObservation(
                    observation,
                    scenario,
                    request_id,
                    local_random,
                    true);
                observation.table =
                    scenario == Scenario::kFiveWay
                        ? race_table.get()
                        : exit_table.get();
                if (scenario == Scenario::kFiveWay) {
                    AddReplyAction(actions, worker, observation);
                    AddStopAction(actions, worker, observation);
                }

                ObservedTask task = ObserveCall(
                    *observation.table,
                    observation,
                    completed,
                    kRoundCalls,
                    all_complete,
                    unused_stable_completed);
                task.Start();
            }

            registered.arrive_and_wait();
            const auto worker_actions =
                CollectActions(actions, worker, local_random);
            race_start.arrive_and_wait();
            ExecuteActions(worker_actions);
        });
    }

    registered.arrive_and_wait();
    race_start.arrive_and_wait();
    executor->ShutdownAndQuit();
    WaitForLoopExit(*loop_thread);
    loop_thread.reset();
    for (auto& worker : workers) {
        worker.join();
    }
    disconnect.join();
    all_complete.Wait();
    if (race_table->Size() != 0 || exit_table->Size() != 0) {
        std::fprintf(
            stderr,
            "te_rpc_race_stress_test left pending loop-exit calls\n");
        std::_Exit(EXIT_FAILURE);
    }
    for (const auto& observation : observations) {
        ValidateObservation(observation, true, counts);
    }

    exit_table.reset();
    race_table.reset();
    executor.reset();
}

void RunLoopExitPhase(Counts& counts) {
    std::array<XorShift64, kWorkerCount> random{
        XorShift64{SeedFor(0) ^ 0xa0761d6478bd642fULL},
        XorShift64{SeedFor(1) ^ 0xe7037ed1a0b428dbULL},
        XorShift64{SeedFor(2) ^ 0x8ebc6af09c88c6e3ULL},
        XorShift64{SeedFor(3) ^ 0x589965cc75374cc3ULL},
    };
    for (std::size_t round = 0; round < kLoopExitRounds; ++round) {
        RunLoopExitRound(round, random, counts);
    }
}

}  // namespace

int main() {
    const Watchdog watchdog{180s};
    Counts counts;
    RunMixedPhase(counts);
    RunLoopExitPhase(counts);

    if (counts.all.invalid != 0 ||
        counts.all.ok == 0 ||
        counts.all.timeout == 0 ||
        counts.all.cancelled == 0 ||
        counts.all.connection_closed == 0 ||
        counts.all.loop_stopped == 0) {
        std::fprintf(
            stderr,
            "te_rpc_race_stress_test validation failed: "
            "invalid=%zu ok=%zu timeout=%zu cancelled=%zu "
            "connection_closed=%zu loop_stopped=%zu\n",
            counts.all.invalid,
            counts.all.ok,
            counts.all.timeout,
            counts.all.cancelled,
            counts.all.connection_closed,
            counts.all.loop_stopped);
        return EXIT_FAILURE;
    }

    const std::size_t valid =
        counts.all.ok +
        counts.all.timeout +
        counts.all.cancelled +
        counts.all.connection_closed +
        counts.all.loop_stopped;
    if (valid != kTotalOperations) {
        std::fprintf(
            stderr,
            "te_rpc_race_stress_test counted %zu of %zu operations\n",
            valid,
            kTotalOperations);
        return EXIT_FAILURE;
    }

    std::printf(
        "te_rpc_race_stress_test passed: "
        "operations=%zu mixed=%zu loop_exit=%zu "
        "ok=%zu timeout=%zu cancelled=%zu "
        "connection_closed=%zu loop_stopped=%zu "
        "five_way_ok=%zu five_way_timeout=%zu "
        "five_way_cancelled=%zu "
        "five_way_connection_closed=%zu "
        "five_way_loop_stopped=%zu five_way_invalid=%zu\n",
        kTotalOperations,
        kMixedOperations,
        kLoopExitOperations,
        counts.all.ok,
        counts.all.timeout,
        counts.all.cancelled,
        counts.all.connection_closed,
        counts.all.loop_stopped,
        counts.five_way.ok,
        counts.five_way.timeout,
        counts.five_way.cancelled,
        counts.five_way.connection_closed,
        counts.five_way.loop_stopped,
        counts.five_way.invalid);
    return EXIT_SUCCESS;
}
