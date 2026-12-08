#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

#include "matchcore/book/order_book.h"
#include "matchcore/book/pmr_pool.h"

namespace {

using Clock = std::chrono::steady_clock;

constexpr std::size_t kDefaultCommandCount = 1'000'000;
constexpr std::size_t kWarmupCommandCount = 20'000;
constexpr std::size_t kRestingOrdersPerCycle = 1'000;
constexpr std::size_t kWorkloadCycle =
    2 * kRestingOrdersPerCycle;
constexpr std::size_t kOrderCapacity = 2'048;

class StdAllocatorOrderNodes {
 public:
  StdAllocatorOrderNodes() = default;
  StdAllocatorOrderNodes(const StdAllocatorOrderNodes&) = delete;
  StdAllocatorOrderNodes& operator=(const StdAllocatorOrderNodes&) = delete;
  StdAllocatorOrderNodes(StdAllocatorOrderNodes&&) = delete;
  StdAllocatorOrderNodes& operator=(StdAllocatorOrderNodes&&) = delete;

  [[nodiscard]] matchcore::OrderNode* Acquire() {
    matchcore::OrderNode* node = nullptr;
    try {
      node = allocator_.allocate(1);
      return std::construct_at(node);
    } catch (...) {
      if (node != nullptr) {
        allocator_.deallocate(node, 1);
      }
      return nullptr;
    }
  }

  void Release(matchcore::OrderNode* node) noexcept {
    std::destroy_at(node);
    allocator_.deallocate(node, 1);
  }

 private:
  std::allocator<matchcore::OrderNode> allocator_;
};

struct NullSink {
  void OnMatchEvent(const trading::MatchEvent&) {}
  void OnL2Delta(const trading::L2LevelDelta&) {}
};

struct BenchmarkResult {
  std::string_view allocator;
  std::chrono::nanoseconds elapsed;
  std::vector<std::uint64_t> latency_ns;
  bool all_processed{true};
  std::size_t remaining_orders{0};
};

[[nodiscard]] trading::OrderCommand MakeCommand(std::size_t index) {
  const std::size_t phase = index % kWorkloadCycle;
  const trading::Side side =
      phase < kRestingOrdersPerCycle ? trading::Side::kBuy
                                     : trading::Side::kSell;
  const auto order_id = static_cast<trading::OrderId>(index + 1);
  return {
      .req_id = order_id,
      .cmd_type = trading::CmdType::kNewOrder,
      .side = side,
      .order_type = trading::OrderType::kLimit,
      .symbol_id = 1,
      .order_id = order_id,
      .account_id = 1'000 + order_id,
      .price = 100,
      .qty = 1,
      .timestamp_ns = static_cast<std::uint64_t>(index),
  };
}

[[nodiscard]] std::vector<trading::OrderCommand> MakeWorkload(
    std::size_t command_count) {
  std::vector<trading::OrderCommand> commands;
  commands.reserve(command_count);
  for (std::size_t index = 0; index < command_count; ++index) {
    commands.push_back(MakeCommand(index));
  }
  return commands;
}

template <typename Book>
[[nodiscard]] BenchmarkResult RunBenchmark(
    std::string_view allocator_name,
    std::span<const trading::OrderCommand> commands) {
  Book book{1};
  NullSink sink;
  BenchmarkResult result{
      .allocator = allocator_name,
      .elapsed = std::chrono::nanoseconds::zero(),
      .latency_ns = std::vector<std::uint64_t>(commands.size()),
  };

  // 每条命令单独采样，整轮耗时用于计算吞吐量。
  const auto start = Clock::now();
  for (std::size_t index = 0; index < commands.size(); ++index) {
    const auto command_start = Clock::now();
    const bool processed = book.Process(commands[index], sink);
    const auto command_end = Clock::now();
    result.latency_ns[index] = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            command_end - command_start)
            .count());
    result.all_processed = result.all_processed && processed;
  }
  result.elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
      Clock::now() - start);
  result.remaining_orders = book.ActiveOrderCount();

  std::sort(result.latency_ns.begin(), result.latency_ns.end());
  return result;
}

[[nodiscard]] std::uint64_t Percentile(
    const std::vector<std::uint64_t>& sorted_latency_ns,
    std::size_t numerator, std::size_t denominator) {
  const std::size_t rank =
      (sorted_latency_ns.size() * numerator + denominator - 1) / denominator;
  return sorted_latency_ns[rank == 0 ? 0 : rank - 1];
}

[[nodiscard]] double ThroughputMillionsPerSecond(
    const BenchmarkResult& result) {
  constexpr double kNanosecondsPerSecond = 1'000'000'000.0;
  return static_cast<double>(result.latency_ns.size()) *
         kNanosecondsPerSecond /
         static_cast<double>(result.elapsed.count()) / 1'000'000.0;
}

[[nodiscard]] double MeanLatencyNs(const BenchmarkResult& result) {
  std::uint64_t total_ns = 0;
  for (const std::uint64_t latency_ns : result.latency_ns) {
    total_ns += latency_ns;
  }
  return static_cast<double>(total_ns) /
         static_cast<double>(result.latency_ns.size());
}

void PrintResult(const BenchmarkResult& result) {
  const auto& latencies = result.latency_ns;
  const std::uint64_t p50 = Percentile(latencies, 50, 100);
  const std::uint64_t p99 = Percentile(latencies, 99, 100);
  const std::uint64_t p999 = Percentile(latencies, 999, 1000);

  std::cout << std::left << std::setw(22) << result.allocator << std::right
            << std::setw(14) << std::fixed << std::setprecision(2)
            << ThroughputMillionsPerSecond(result) << std::setw(14)
            << MeanLatencyNs(result) << std::setw(12) << p50 << std::setw(12)
            << p99 << std::setw(12) << p999 << '\n';
}

[[nodiscard]] bool IsValid(const BenchmarkResult& result) {
  return result.all_processed && result.remaining_orders == 0 &&
         !result.latency_ns.empty();
}

}  // namespace

int main(int argc, char** argv) {
  std::size_t requested_commands = kDefaultCommandCount;
  if (argc > 2) {
    std::cerr << "Usage: match_bench [command_count]\n";
    return 2;
  }
  if (argc == 2) {
    const std::string_view text{argv[1]};
    const auto [end, error] =
        std::from_chars(text.data(), text.data() + text.size(),
                        requested_commands);
    if (error != std::errc{} || end != text.data() + text.size() ||
        requested_commands == 0) {
      std::cerr << "command_count must be a positive integer\n";
      return 2;
    }
  }

  const std::size_t command_count =
      requested_commands / kWorkloadCycle * kWorkloadCycle;
  if (command_count == 0) {
    std::cerr << "command_count must be at least " << kWorkloadCycle << '\n';
    return 2;
  }
  if (command_count != requested_commands) {
    std::cout << "Rounded command_count from " << requested_commands << " to "
              << command_count << " to finish complete workload cycles\n";
  }

  const auto workload = MakeWorkload(command_count);
  const std::size_t warmup_count =
      std::min(kWarmupCommandCount, workload.size());
  const auto warmup =
      std::span<const trading::OrderCommand>(workload).first(warmup_count);
  using PmrBook = matchcore::OrderBook<kOrderCapacity>;
  using StdBook =
      matchcore::OrderBook<kOrderCapacity, StdAllocatorOrderNodes>;

  static_cast<void>(RunBenchmark<PmrBook>("pmr::OrderPool", warmup));
  static_cast<void>(RunBenchmark<StdBook>("std::allocator", warmup));

  const BenchmarkResult pmr_result =
      RunBenchmark<PmrBook>("pmr::OrderPool", workload);
  const BenchmarkResult std_result =
      RunBenchmark<StdBook>("std::allocator", workload);

  std::cout << "MatchCore pure matching benchmark: " << command_count
            << " commands, " << kRestingOrdersPerCycle
            << " resting orders per cycle\n\n";
  std::cout << std::left << std::setw(22) << "Allocator" << std::right
            << std::setw(14) << "M cmd/s" << std::setw(14) << "mean ns"
            << std::setw(12) << "P50 ns" << std::setw(12) << "P99 ns"
            << std::setw(12) << "P99.9 ns" << '\n';
  PrintResult(pmr_result);
  PrintResult(std_result);

  if (!IsValid(pmr_result) || !IsValid(std_result)) {
    std::cerr << "Benchmark validation failed\n";
    return 1;
  }

  const double throughput_ratio =
      ThroughputMillionsPerSecond(pmr_result) /
      ThroughputMillionsPerSecond(std_result);
  std::cout << "\npmr::OrderPool / std::allocator throughput: "
            << std::fixed << std::setprecision(2) << throughput_ratio << "x\n";
  return 0;
}
