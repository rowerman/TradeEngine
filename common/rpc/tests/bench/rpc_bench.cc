#include "te/rpc/rpc_client.h"

#include "te/coro/async_scope.h"
#include "te/coro/sync_wait.h"
#include "te/coro/task.h"
#include "te/net/event_loop.h"
#include "te/net/event_loop_thread.h"
#include "te/net/inet_address.h"
#include "te/net/base/logging.h"
#include "te/rpc/rpc_server.h"
#include "te/rpc/types.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <future>
#include <iomanip>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

constexpr std::uint32_t kEchoMethod = 1;
constexpr auto kDelayedAckThreshold = std::chrono::milliseconds{40};
constexpr int kThreadCounts[] = {1, 4};
constexpr int kConcurrencies[] = {1, 16, 64};
constexpr std::size_t kPayloadSizes[] = {256, 4096};

struct Config {
    std::chrono::milliseconds duration{500};
    std::chrono::milliseconds warmup{200};
};

struct PhaseResult {
    std::vector<std::uint64_t> samples_ns;
    std::uint64_t errors{0};
    double elapsed_seconds{0.0};
};

struct CellResult {
    int threads{0};
    int concurrency{0};
    std::size_t payload_bytes{0};
    double qps{0.0};
    double p50_us{0.0};
    double p99_us{0.0};
    double p999_us{0.0};
    std::uint64_t errors{0};
    bool tail_pass{false};
};

struct WorkerTally {
    std::vector<std::uint64_t> samples_ns;
    std::uint64_t errors{0};
    Clock::time_point last_completion{};
};

te::coro::Task<void> RunWorker(
    te::rpc::RpcClient& client,
    const std::string& payload,
    te::rpc::CallOptions options,
    Clock::time_point submit_deadline,
    bool record_samples,
    WorkerTally& tally) {
    while (true) {
        const auto start = Clock::now();
        if (start >= submit_deadline) {
            break;
        }

        bool threw = false;
        te::rpc::RpcResult result;
        try {
            result = co_await client.Call(
                kEchoMethod,
                payload,
                options);
        } catch (...) {
            threw = true;
        }
        const auto end = Clock::now();

        if (threw ||
            result.status != te::rpc::RpcStatus::kOk ||
            result.payload != payload) {
            ++tally.errors;
        }
        tally.last_completion =
            std::max(tally.last_completion, end);
        if (record_samples) {
            const auto elapsed =
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    end - start);
            tally.samples_ns.push_back(
                static_cast<std::uint64_t>(elapsed.count()));
        }
    }
    co_return;
}

class ClientEndpoint {
public:
    ClientEndpoint(std::uint16_t port, int index)
        : thread_(
              nullptr,
              "rpc-bench-client-" + std::to_string(index)),
          loop_(thread_.StartLoop()) {
        if (loop_ == nullptr) {
            throw std::runtime_error("failed to start client event loop");
        }

        te::rpc::RpcClientOptions options;
        options.name =
            "rpc-bench-client-" + std::to_string(index);
        options.enable_retry = false;
        client_ = std::make_unique<te::rpc::RpcClient>(
            loop_,
            te::net::InetAddress("127.0.0.1", port, false),
            std::move(options));
        client_->Connect();
    }

    ~ClientEndpoint() {
        Stop();
    }

    ClientEndpoint(const ClientEndpoint&) = delete;
    ClientEndpoint& operator=(const ClientEndpoint&) = delete;

    void Spawn(te::coro::Task<void>&& task) {
        scope_.Spawn(std::move(task));
    }

    void Join() {
        te::coro::SyncWait(scope_.Join());
    }

    [[nodiscard]] te::rpc::RpcClient& Client() noexcept {
        return *client_;
    }

    void Stop() noexcept {
        if (client_) {
            // RpcClient::Stop invalidates its loop executor before closing
            // connections, so later shutdown callbacks cannot complete calls.
            client_->Stop();
        }
    }

    void DrainLoop() {
        auto processed = std::make_shared<std::promise<void>>();
        auto future = processed->get_future();
        const bool queued = thread_.QueueIfRunning(
            [processed = std::move(processed)]() {
                processed->set_value();
            });
        if (!queued) {
            throw std::runtime_error(
                "failed to queue client loop drain barrier");
        }
        future.get();
    }

private:
    te::net::EventLoopThread thread_;
    te::net::EventLoop* loop_;
    std::unique_ptr<te::rpc::RpcClient> client_;
    te::coro::AsyncScope scope_;
};

class BenchServer {
public:
    explicit BenchServer(int io_threads)
        : base_thread_(nullptr, "rpc-bench-server-base"),
          loop_(base_thread_.StartLoop()) {
        if (loop_ == nullptr) {
            throw std::runtime_error("failed to start server base loop");
        }

        te::rpc::RpcServerOptions options;
        options.io_threads = io_threads;
        options.name =
            "rpc-bench-server-" + std::to_string(io_threads);
        server_ = std::make_unique<te::rpc::RpcServer>(
            loop_,
            te::net::InetAddress(0, true, false),
            std::move(options));
        const bool registered = server_->RegisterMethod(
            kEchoMethod,
            [](std::string payload)
                -> te::coro::Task<te::rpc::RpcResult> {
                co_return te::rpc::RpcResult{
                    te::rpc::RpcStatus::kOk,
                    std::move(payload)};
            });
        int saved_errno = 0;
        if (!registered || !server_->Start(&saved_errno)) {
            Stop();
            throw std::runtime_error(
                "failed to start echo server, errno " +
                std::to_string(saved_errno));
        }
        port_ = server_->LocalAddress().Port();
    }

    ~BenchServer() {
        Stop();
    }

    BenchServer(const BenchServer&) = delete;
    BenchServer& operator=(const BenchServer&) = delete;

    [[nodiscard]] std::uint16_t Port() const noexcept {
        return port_;
    }

    void Stop() noexcept {
        if (server_) {
            server_->Stop();
            server_.reset();
        }
    }

private:
    te::net::EventLoopThread base_thread_;
    te::net::EventLoop* loop_;
    std::unique_ptr<te::rpc::RpcServer> server_;
    std::uint16_t port_{0};
};

PhaseResult RunPhase(
    std::vector<std::unique_ptr<ClientEndpoint>>& clients,
    int concurrency,
    const std::string& payload,
    std::chrono::milliseconds duration,
    bool record_samples) {
    const auto started = Clock::now();
    const auto submit_deadline = started + duration;
    std::vector<WorkerTally> tallies(
        static_cast<std::size_t>(concurrency));

    te::rpc::CallOptions options;
    options.timeout = std::chrono::seconds{5};
    options.enable_crc32c = true;
    options.max_retries = 0;

    for (std::size_t index = 0;
         index < tallies.size();
         ++index) {
        ClientEndpoint& client =
            *clients[index % clients.size()];
        client.Spawn(RunWorker(
            client.Client(),
            payload,
            options,
            submit_deadline,
            record_samples,
            tallies[index]));
    }
    for (const auto& client : clients) {
        client->Join();
    }

    PhaseResult result;
    Clock::time_point last_completion = started;
    for (auto& tally : tallies) {
        result.errors += tally.errors;
        last_completion =
            std::max(last_completion, tally.last_completion);
        if (record_samples) {
            result.samples_ns.insert(
                result.samples_ns.end(),
                tally.samples_ns.begin(),
                tally.samples_ns.end());
        }
    }
    const auto elapsed = last_completion - started;
    result.elapsed_seconds =
        std::chrono::duration<double>(elapsed).count();
    return result;
}

std::uint64_t Percentile(
    const std::vector<std::uint64_t>& sorted_samples,
    double percentile) {
    if (sorted_samples.empty()) {
        return 0;
    }
    const long double rank = std::ceil(
        static_cast<long double>(sorted_samples.size()) *
        static_cast<long double>(percentile) / 100.0L);
    const auto index = std::min(
        sorted_samples.size() - 1,
        static_cast<std::size_t>(rank > 1.0L ? rank - 1.0L : 0.0L));
    return sorted_samples[index];
}

double NanosecondsToMicroseconds(std::uint64_t nanoseconds) {
    return static_cast<double>(nanoseconds) / 1000.0;
}

CellResult RunCell(
    int threads,
    int concurrency,
    std::size_t payload_bytes,
    const Config& config) {
    BenchServer server(threads);
    std::vector<std::unique_ptr<ClientEndpoint>> clients;
    clients.reserve(static_cast<std::size_t>(threads));
    for (int index = 0; index < threads; ++index) {
        clients.push_back(std::make_unique<ClientEndpoint>(
            server.Port(),
            index));
    }

    const std::string payload(payload_bytes, 'x');
    (void)RunPhase(
        clients,
        concurrency,
        payload,
        config.warmup,
        false);
    PhaseResult measured = RunPhase(
        clients,
        concurrency,
        payload,
        config.duration,
        true);

    for (const auto& client : clients) {
        client->Stop();
    }
    for (auto& client : clients) {
        client->DrainLoop();
    }
    server.Stop();
    clients.clear();

    CellResult result;
    result.threads = threads;
    result.concurrency = concurrency;
    result.payload_bytes = payload_bytes;
    result.errors = measured.errors;
    if (measured.elapsed_seconds > 0.0) {
        result.qps =
            static_cast<double>(measured.samples_ns.size()) /
            measured.elapsed_seconds;
    }

    std::sort(
        measured.samples_ns.begin(),
        measured.samples_ns.end());
    result.p50_us = NanosecondsToMicroseconds(
        Percentile(measured.samples_ns, 50.0));
    result.p99_us = NanosecondsToMicroseconds(
        Percentile(measured.samples_ns, 99.0));
    result.p999_us = NanosecondsToMicroseconds(
        Percentile(measured.samples_ns, 99.9));
    result.tail_pass =
        !measured.samples_ns.empty() &&
        result.p99_us <
            static_cast<double>(
                std::chrono::duration_cast<
                    std::chrono::microseconds>(
                    kDelayedAckThreshold)
                    .count());
    return result;
}

bool ParsePositiveMilliseconds(
    std::string_view text,
    std::chrono::milliseconds& output) {
    std::uint64_t value = 0;
    const auto parsed = std::from_chars(
        text.data(),
        text.data() + text.size(),
        value);
    constexpr std::uint64_t kMaximumMilliseconds =
        static_cast<std::uint64_t>(
            std::chrono::milliseconds::max().count());
    if (parsed.ec != std::errc{} ||
        parsed.ptr != text.data() + text.size() ||
        value == 0 ||
        value > kMaximumMilliseconds) {
        return false;
    }
    output = std::chrono::milliseconds{value};
    return true;
}

void PrintUsage(std::string_view program) {
    std::cout
        << "Usage: " << program
        << " [--duration-ms N] [--warmup-ms N]\n"
        << "Defaults: --duration-ms 500 --warmup-ms 200\n";
}

bool ParseConfig(
    int argc,
    char** argv,
    Config& config) {
    for (int index = 1; index < argc; ++index) {
        const std::string_view argument(argv[index]);
        if (argument == "--help" || argument == "-h") {
            PrintUsage(argv[0]);
            std::exit(0);
        }
        if (argument != "--duration-ms" &&
            argument != "--warmup-ms") {
            std::cerr
                << "Unknown option: " << argument << '\n';
            return false;
        }
        if (index + 1 >= argc) {
            std::cerr
                << "Missing value for " << argument << '\n';
            return false;
        }

        std::chrono::milliseconds value;
        if (!ParsePositiveMilliseconds(argv[++index], value)) {
            std::cerr
                << "Expected a positive millisecond value for "
                << argument << '\n';
            return false;
        }
        if (argument == "--duration-ms") {
            config.duration = value;
        } else {
            config.warmup = value;
        }
    }
    return true;
}

void PrintHeader(const Config& config) {
    std::cout
        << "RPC throughput and tail-latency benchmark\n"
        << "Protocol: raw echo payload + CRC32C enabled (default); "
        << "RaftKV baseline uses Protobuf + IEEE CRC32, so results "
        << "are not directly comparable.\n"
        << "IO threads: server and client loops; concurrency: total "
        << "outstanding calls per run.\n"
        << "Duration: " << config.duration.count()
        << " ms/cell; warmup: " << config.warmup.count()
        << " ms/cell\n"
        << "Tail check: PASS when P99 < 40 ms (delayed-ACK guard); "
        << "WARN otherwise.\n";
}

void PrintCell(const CellResult& result) {
    std::cout
        << std::left << std::setw(11) << result.threads
        << std::setw(11) << result.concurrency
        << std::setw(11) << result.payload_bytes
        << std::right << std::fixed << std::setprecision(1)
        << std::setw(14) << result.qps
        << std::setw(12) << result.p50_us
        << std::setw(12) << result.p99_us
        << std::setw(13) << result.p999_us
        << std::setw(10) << result.errors
        << "  " << (result.tail_pass ? "PASS" : "WARN")
        << '\n';
}

}  // namespace

int main(int argc, char** argv) {
    Config config;
    if (!ParseConfig(argc, argv, config)) {
        PrintUsage(argv[0]);
        return 2;
    }

    te::net::SetLogLevel(te::net::Logger::kWarn);
    PrintHeader(config);
    std::cout
        << std::left << std::setw(11) << "IO threads"
        << std::setw(11) << "Concurr."
        << std::setw(11) << "Payload B"
        << std::right << std::setw(14) << "QPS(req/s)"
        << std::setw(12) << "P50(us)"
        << std::setw(12) << "P99(us)"
        << std::setw(13) << "P99.9(us)"
        << std::setw(10) << "Errors"
        << "  Tail\n";

    bool failed = false;
    try {
        for (const int threads : kThreadCounts) {
            for (const int concurrency : kConcurrencies) {
                for (const std::size_t payload_bytes :
                     kPayloadSizes) {
                    const CellResult result = RunCell(
                        threads,
                        concurrency,
                        payload_bytes,
                        config);
                    PrintCell(result);
                    failed =
                        failed ||
                        result.errors != 0 ||
                        !result.tail_pass;
                }
            }
        }
    } catch (const std::exception& error) {
        std::cerr
            << "Benchmark failed: " << error.what() << '\n';
        return 1;
    }
    return failed ? 1 : 0;
}
