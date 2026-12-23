#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <vector>

#include "matchcore/book/order_book.h"

namespace {

using Clock = std::chrono::steady_clock;

constexpr std::size_t kCapacity = 8'192;
constexpr std::size_t kRestingOrders = 1'000;
constexpr std::size_t kCycleSize = 2 * kRestingOrders;
constexpr std::size_t kPriceLevelCount = 200;
constexpr std::size_t kMeasuredCommands = 500'000;

struct CountingSink {
  std::uint64_t events{0};

  void OnMatchEvent(const trading::MatchEvent&) { ++events; }
  void OnL2Delta(const trading::L2LevelDelta&) { ++events; }
};

[[nodiscard]] trading::OrderCommand MakeCommand(std::size_t index) {
  const std::size_t phase = index % kCycleSize;
  const bool is_buy = phase < kRestingOrders;
  const auto order_id = static_cast<trading::OrderId>(index + 1);
  return {
      .req_id = order_id,
      .cmd_type = trading::CmdType::kNewOrder,
      .side = is_buy ? trading::Side::kBuy : trading::Side::kSell,
      .order_type = trading::OrderType::kLimit,
      .symbol_id = 1,
      .order_id = order_id,
      .account_id = order_id,
      .price = is_buy
                   ? static_cast<trading::Price>(
                         100 + phase % kPriceLevelCount)
                   : 100,
      .qty = 1,
      .timestamp_ns = index,
  };
}

template <matchcore::PriceLevelLayout Layout>
struct BenchmarkResult {
  std::uint64_t elapsed_ns{0};
  std::uint64_t events{0};
  bool valid{false};
};

template <matchcore::PriceLevelLayout Layout>
[[nodiscard]] BenchmarkResult<Layout> RunLayoutBenchmark(
    const std::vector<trading::OrderCommand>& commands) {
  matchcore::OrderBook<
      kCapacity, matchcore::OrderPool<matchcore::OrderNode, kCapacity>,
      Layout>
      book{1};
  CountingSink sink;
  const auto start = Clock::now();
  bool processed = true;
  for (const auto& command : commands) {
    processed = book.Process(command, sink) && processed;
  }
  const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
      Clock::now() - start);
  return {
      .elapsed_ns = static_cast<std::uint64_t>(elapsed.count()),
      .events = sink.events,
      .valid = processed && book.ActiveOrderCount() == 0,
  };
}

void RunSnapshotBenchmark() {
  matchcore::OrderBook<kCapacity> book{1};
  CountingSink sink;
  for (std::size_t index = 0; index < 4'096; ++index) {
    const auto order_id = static_cast<trading::OrderId>(index + 1);
    if (!book.Process({
                          .req_id = order_id,
                          .cmd_type = trading::CmdType::kNewOrder,
                          .side = trading::Side::kBuy,
                          .order_type = trading::OrderType::kLimit,
                          .symbol_id = 1,
                          .order_id = order_id,
                          .account_id = order_id,
                          .price = 100,
                          .qty = 1,
                          .timestamp_ns = index,
                      },
                      sink)) {
      std::cerr << "snapshot benchmark setup failed\n";
      return;
    }
  }

  const auto begin_start = Clock::now();
  book.BeginOrderSnapshot();
  const auto begin_ns =
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          Clock::now() - begin_start)
          .count();

  std::vector<matchcore::OrderSnapshot> chunk;
  std::size_t step_count = 0;
  std::uint64_t max_step_ns = 0;
  while (true) {
    chunk.clear();
    const auto step_start = Clock::now();
    const bool completed = book.AdvanceOrderSnapshot(256, chunk);
    const std::uint64_t step_ns =
        static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                Clock::now() - step_start)
                .count());
    max_step_ns = std::max(max_step_ns, step_ns);
    ++step_count;
    if (completed) {
      break;
    }
  }

  std::cout << "snapshot_begin_ns=" << begin_ns
            << ",snapshot_steps=" << step_count
            << ",snapshot_max_step_ns=" << max_step_ns << '\n';
}

}  // namespace

int main() {
  std::vector<trading::OrderCommand> commands;
  commands.reserve(kMeasuredCommands + kCycleSize);
  for (std::size_t index = 0;
       index < kMeasuredCommands + kCycleSize; ++index) {
    commands.push_back(MakeCommand(index));
  }

  CountingSink warmup_sink;
  matchcore::OrderBook<kCapacity> warmup_book{1};
  for (std::size_t index = 0; index < kCycleSize; ++index) {
    static_cast<void>(warmup_book.Process(commands[index], warmup_sink));
  }
  commands.erase(commands.begin(), commands.begin() +
                                      static_cast<std::ptrdiff_t>(kCycleSize));

  const auto flat =
      RunLayoutBenchmark<matchcore::PriceLevelLayout::kFlatOrdered>(commands);
  const auto sparse =
      RunLayoutBenchmark<matchcore::PriceLevelLayout::kSparseOrdered>(commands);
  if (!flat.valid || !sparse.valid) {
    std::cerr << "layout benchmark validation failed\n";
    return 1;
  }

  const double flat_ns =
      static_cast<double>(flat.elapsed_ns) / commands.size();
  const double sparse_ns =
      static_cast<double>(sparse.elapsed_ns) / commands.size();
  std::cout << std::fixed << std::setprecision(2)
            << "flat_ordered_ns_per_op=" << flat_ns
            << ",sparse_ordered_ns_per_op=" << sparse_ns << '\n';
  RunSnapshotBenchmark();
  return 0;
}
