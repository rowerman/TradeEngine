#include "matchcore/book/order_book.h"
#include "telemetry/clock.h"
#include "telemetry/hdr_histogram.h"
#include "telemetry/thread_affinity.h"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <limits>
#include <string_view>
#include <vector>

namespace {

constexpr std::size_t kDefaultCommandCount = 500'000;
constexpr std::size_t kWarmupCommandCount = 20'000;
constexpr std::size_t kRestingOrdersPerCycle = 1'000;
constexpr std::size_t kWorkloadCycle = 2 * kRestingOrdersPerCycle;
constexpr std::size_t kOrderCapacity = 2'048;
constexpr int kDefaultRealtimePriority = 20;

using OrderBook = matchcore::OrderBook<kOrderCapacity>;

struct Options {
  std::size_t command_count{kDefaultCommandCount};
  int core{-1};
  int realtime_priority{kDefaultRealtimePriority};
  bool tuned{false};
};

struct NullSink {
  void OnMatchEvent(const trading::MatchEvent&) {}
  void OnL2Delta(const trading::L2LevelDelta&) {}
};

trading::OrderCommand MakeCommand(std::size_t index) {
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

std::vector<trading::OrderCommand> MakeWorkload(std::size_t command_count) {
  std::vector<trading::OrderCommand> commands;
  commands.reserve(command_count);
  for (std::size_t index = 0; index < command_count; ++index) {
    commands.push_back(MakeCommand(index));
  }
  return commands;
}

template <typename Value>
bool ParseInteger(std::string_view text, Value& output) {
  const auto [end, error] =
      std::from_chars(text.data(), text.data() + text.size(), output);
  return error == std::errc{} && end == text.data() + text.size();
}

bool ParseOptions(int argc, char** argv, Options& options) {
  for (int index = 1; index < argc; ++index) {
    const std::string_view argument{argv[index]};
    if (index + 1 >= argc) {
      return false;
    }
    const std::string_view value{argv[++index]};
    if (argument == "--orders") {
      if (!ParseInteger(value, options.command_count) ||
          options.command_count < kWorkloadCycle) {
        return false;
      }
    } else if (argument == "--mode") {
      if (value == "default") {
        options.tuned = false;
      } else if (value == "tuned") {
        options.tuned = true;
      } else {
        return false;
      }
    } else if (argument == "--core") {
      if (!ParseInteger(value, options.core) || options.core < 0) {
        return false;
      }
    } else if (argument == "--realtime-priority") {
      if (!ParseInteger(value, options.realtime_priority) ||
          options.realtime_priority <= 0 ||
          options.realtime_priority > 99) {
        return false;
      }
    } else {
      return false;
    }
  }
  return !options.tuned || options.core >= 0;
}

void PrintUsage(std::ostream& os) {
  os << "Usage: telemetry_latency_baseline [options]\n"
     << "  --orders N                 default 500000\n"
     << "  --mode default|tuned      default default\n"
     << "  --core CPU                required for tuned mode\n"
     << "  --realtime-priority N     default 20; fallback is logged\n";
}

void PrintCsv(
    const Options& options,
    std::uint64_t measured_commands,
    std::uint64_t elapsed_ns,
    const telemetry::HdrHistogram& histogram,
    bool pinned,
    bool memory_locked,
    bool realtime_applied) {
  const double commands_per_second =
      elapsed_ns == 0
          ? 0.0
          : static_cast<double>(measured_commands) * 1'000'000'000.0 /
                static_cast<double>(elapsed_ns);
  std::cout
      << "mode,orders,p50_ns,p90_ns,p99_ns,p99_9_ns,p99_99_ns,max_ns,"
         "commands_per_second,core,pinned,memory_locked,realtime_applied,"
         "elapsed_ns\n"
      << (options.tuned ? "tuned" : "default") << ',' << measured_commands
      << ',' << histogram.ValueAtPercentile(50.0)
      << ',' << histogram.ValueAtPercentile(90.0)
      << ',' << histogram.ValueAtPercentile(99.0)
      << ',' << histogram.ValueAtPercentile(99.9)
      << ',' << histogram.ValueAtPercentile(99.99)
      << ',' << histogram.Max()
      << ',' << std::fixed << std::setprecision(2) << commands_per_second
      << ',' << options.core
      << ',' << (pinned ? 1 : 0)
      << ',' << (memory_locked ? 1 : 0)
      << ',' << (realtime_applied ? 1 : 0)
      << ',' << elapsed_ns << '\n';
}

}  // namespace

int main(int argc, char** argv) {
  Options options;
  if (!ParseOptions(argc, argv, options)) {
    PrintUsage(std::cerr);
    return 2;
  }

  const std::size_t command_count =
      options.command_count / kWorkloadCycle * kWorkloadCycle;
  if (command_count != options.command_count) {
    std::cerr << "Rounded command_count from " << options.command_count
              << " to " << command_count << '\n';
  }

  const std::vector<trading::OrderCommand> workload =
      MakeWorkload(command_count);
  OrderBook book{1};
  NullSink sink;
  const std::size_t warmup_count =
      std::min(kWarmupCommandCount, workload.size());
  for (std::size_t index = 0; index < warmup_count; ++index) {
    if (!book.Process(workload[index], sink)) {
      std::cerr << "Warmup command failed at index " << index << '\n';
      return 1;
    }
  }
  if (book.ActiveOrderCount() != 0) {
    std::cerr << "Warmup did not finish complete workload cycles\n";
    return 1;
  }

  telemetry::HdrHistogram histogram;
  histogram.Reset();

  bool pinned = false;
  bool memory_locked = false;
  bool realtime_applied = false;
  if (options.tuned) {
    // 初始化完成后应用系统调优，避免预热缺页影响绑核锁页结果。
    if (!telemetry::PinCurrentThread(options.core, &std::cerr)) {
      return 1;
    }
    pinned = true;
    if (!telemetry::LockProcessMemory(&std::cerr)) {
      return 1;
    }
    memory_locked = true;
    realtime_applied = telemetry::SetRealtimePriority(
        options.realtime_priority, &std::cerr);
  }

  bool all_processed = true;
  const std::uint64_t measured_start_ns = telemetry::NowNs();
  for (const auto& command : workload) {
    const std::uint64_t command_start_ns = telemetry::NowNs();
    all_processed =
        book.Process(command, sink) && all_processed;
    const std::uint64_t command_end_ns = telemetry::NowNs();
    if (command_end_ns >= command_start_ns) {
      histogram.RecordValue(command_end_ns - command_start_ns);
    }
  }
  const std::uint64_t elapsed_ns =
      telemetry::NowNs() - measured_start_ns;

  if (!all_processed || book.ActiveOrderCount() != 0 ||
      histogram.Count() != command_count || elapsed_ns == 0) {
    std::cerr << "Baseline validation failed: processed="
              << all_processed << ", remaining="
              << book.ActiveOrderCount() << ", samples="
              << histogram.Count() << '\n';
    return 1;
  }

  PrintCsv(
      options,
      histogram.Count(),
      elapsed_ns,
      histogram,
      pinned,
      memory_locked,
      realtime_applied);
  return 0;
}
