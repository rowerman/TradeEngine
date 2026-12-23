#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <pthread.h>
#include <sched.h>
#include <string_view>
#include <sys/resource.h>
#include <thread>
#include <vector>

#include "matchcore/common/spsc_queue.h"
#include "trading_common/spin_wait.h"

namespace {

using Clock = std::chrono::steady_clock;

constexpr std::size_t kDefaultMessageCount = 50'000;
constexpr std::uint64_t kPublishIntervalNs = 20'000;
constexpr std::uint64_t kCompetitorRunNs = 10'000;

struct TimedMessage {
  std::uint64_t published_ns;
};

struct BenchmarkResult {
  std::string_view policy;
  std::uint64_t p50_ns;
  std::uint64_t p99_ns;
  std::uint64_t p999_ns;
  std::uint64_t context_switches;
  std::chrono::nanoseconds elapsed;
};

[[nodiscard]] std::uint64_t NowNs() {
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          Clock::now().time_since_epoch())
          .count());
}

[[nodiscard]] bool PinCurrentThread(int cpu) {
  cpu_set_t cpus;
  CPU_ZERO(&cpus);
  CPU_SET(cpu, &cpus);
  return pthread_setaffinity_np(
             pthread_self(), sizeof(cpus), &cpus) == 0;
}

[[nodiscard]] std::vector<int> AllowedCpus() {
  cpu_set_t cpus;
  CPU_ZERO(&cpus);
  if (sched_getaffinity(0, sizeof(cpus), &cpus) != 0) {
    return {};
  }
  std::vector<int> allowed;
  for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
    if (CPU_ISSET(cpu, &cpus)) {
      allowed.push_back(cpu);
    }
  }
  return allowed;
}

[[nodiscard]] std::uint64_t Percentile(
    const std::vector<std::uint64_t>& sorted,
    std::size_t numerator,
    std::size_t denominator) {
  const std::size_t rank =
      (sorted.size() * numerator + denominator - 1) / denominator;
  return sorted[rank == 0 ? 0 : rank - 1];
}

[[nodiscard]] BenchmarkResult RunBenchmark(
    std::string_view name,
    trading::SpinWaitPolicy policy,
    std::size_t message_count,
    int consumer_cpu,
    int producer_cpu,
    bool use_competitor) {
  matchcore::SpscRingBuffer<TimedMessage, 64> queue;
  std::vector<std::uint64_t> latencies(message_count);
  std::vector<std::uint64_t> sorted_latencies(message_count);
  std::atomic<bool> consumer_ready{false};
  std::atomic<bool> competitor_ready{false};
  std::atomic<bool> started{false};
  std::atomic<bool> stop_competitor{false};
  std::atomic<std::uint64_t> start_ns{0};
  std::atomic<std::uint64_t> end_ns{0};
  std::atomic<std::uint64_t> context_switches{0};
  std::atomic<bool> setup_failed{false};

  // 同核竞争者用于放大主动让出差异，不改变队列协议。
  std::thread competitor;
  if (use_competitor) {
    competitor = std::thread([&] {
      if (!PinCurrentThread(consumer_cpu)) {
        setup_failed.store(true, std::memory_order_release);
      }
      competitor_ready.store(true, std::memory_order_release);
      while (!stop_competitor.load(std::memory_order_acquire)) {
        const std::uint64_t until = NowNs() + kCompetitorRunNs;
        while (NowNs() < until) {
          trading::CpuRelax();
        }
        std::this_thread::yield();
      }
    });
  } else {
    competitor_ready.store(true, std::memory_order_release);
  }

  std::thread consumer([&] {
    if (!PinCurrentThread(consumer_cpu)) {
      setup_failed.store(true, std::memory_order_release);
    }
    trading::SpinWait wait(policy);
    consumer_ready.store(true, std::memory_order_release);
    while (!started.load(std::memory_order_acquire)) {
      trading::CpuRelax();
    }

    rusage before{};
    getrusage(RUSAGE_THREAD, &before);
    // 对齐热路径：队列为空时等待，取得消息后开始新一轮退避。
    for (std::uint64_t& latency : latencies) {
      TimedMessage message{};
      while (!queue.TryPop(message)) {
        wait.Wait();
      }
      wait.Reset();
      latency = NowNs() - message.published_ns;
    }
    rusage after{};
    getrusage(RUSAGE_THREAD, &after);
    const std::uint64_t switches =
        static_cast<std::uint64_t>(after.ru_nvcsw - before.ru_nvcsw) +
        static_cast<std::uint64_t>(after.ru_nivcsw - before.ru_nivcsw);
    context_switches.store(switches, std::memory_order_release);
    end_ns.store(NowNs(), std::memory_order_release);
    if (use_competitor) {
      stop_competitor.store(true, std::memory_order_release);
    }
  });

  std::thread producer([&] {
    if (!PinCurrentThread(producer_cpu)) {
      setup_failed.store(true, std::memory_order_release);
    }
    while (!consumer_ready.load(std::memory_order_acquire) ||
           !competitor_ready.load(std::memory_order_acquire)) {
      trading::CpuRelax();
    }

    const std::uint64_t first_publish = NowNs() + kPublishIntervalNs;
    start_ns.store(first_publish - kPublishIntervalNs,
                   std::memory_order_release);
    started.store(true, std::memory_order_release);

    for (std::size_t index = 0; index < message_count; ++index) {
      const std::uint64_t deadline =
          first_publish + index * kPublishIntervalNs;
      while (NowNs() < deadline) {
        trading::CpuRelax();
      }
      const TimedMessage message{NowNs()};
      while (!queue.TryPush(message)) {
        std::this_thread::yield();
      }
    }
  });

  producer.join();
  consumer.join();
  if (competitor.joinable()) {
    competitor.join();
  }
  if (setup_failed.load(std::memory_order_acquire)) {
    std::cerr << "failed to bind benchmark thread to requested CPU\n";
    std::exit(1);
  }

  sorted_latencies = latencies;
  std::sort(sorted_latencies.begin(), sorted_latencies.end());
  return {
      .policy = name,
      .p50_ns = Percentile(sorted_latencies, 50, 100),
      .p99_ns = Percentile(sorted_latencies, 99, 100),
      .p999_ns = Percentile(sorted_latencies, 999, 1000),
      .context_switches =
          context_switches.load(std::memory_order_acquire),
      .elapsed = std::chrono::nanoseconds(
          end_ns.load(std::memory_order_acquire) -
          start_ns.load(std::memory_order_acquire)),
  };
}

void PrintResult(std::string_view scenario,
                 const BenchmarkResult& result,
                 std::size_t message_count) {
  const double switches_per_message =
      static_cast<double>(result.context_switches) /
      static_cast<double>(message_count);
  std::cout << scenario << ","
            << result.policy << ","
            << result.p50_ns << ","
            << result.p99_ns << ","
            << result.p999_ns << ","
            << result.context_switches << ","
            << switches_per_message << ","
            << result.elapsed.count() << "\n";
}

}  // namespace

int main(int argc, char**) {
  if (argc != 1) {
    std::cerr << "Usage: spin_wait_bench\n";
    return 2;
  }
  const std::vector<int> allowed = AllowedCpus();
  if (allowed.size() < 2) {
    std::cerr << "spin_wait_bench requires at least two allowed CPUs\n";
    return 2;
  }

  const int consumer_cpu = allowed[0];
  const int producer_cpu = allowed[1];
  std::cout << "scenario,policy,p50_ns,p99_ns,p99.9_ns,context_switches,"
               "switches_per_message,elapsed_ns\n";
  PrintResult(
      "isolated_latency",
      RunBenchmark("tiered", trading::SpinWaitPolicy::kTiered,
                   kDefaultMessageCount, consumer_cpu, producer_cpu, false),
      kDefaultMessageCount);
  PrintResult(
      "isolated_latency",
      RunBenchmark("pinned_busy_wait",
                   trading::SpinWaitPolicy::kPinnedBusyWait,
                   kDefaultMessageCount, consumer_cpu, producer_cpu, false),
      kDefaultMessageCount);
  PrintResult(
      "context_switches",
      RunBenchmark("tiered", trading::SpinWaitPolicy::kTiered,
                   kDefaultMessageCount, consumer_cpu, producer_cpu, true),
      kDefaultMessageCount);
  PrintResult(
      "context_switches",
      RunBenchmark("pinned_busy_wait",
                   trading::SpinWaitPolicy::kPinnedBusyWait,
                   kDefaultMessageCount, consumer_cpu, producer_cpu, true),
      kDefaultMessageCount);
}
