#include <algorithm>
#include <barrier>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <optional>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

#include "omsledger/coro/report_dispatcher.h"
#include "trading_common/events.h"

namespace {

constexpr std::size_t kDefaultEventCount = 1'000'000;
constexpr std::size_t kDefaultQueueCapacity = 8'192;
constexpr std::size_t kWarmupEventCount = 100'000;

class NoopTransactionSink final : public oms::ReportTransactionSink {
 public:
  bool CommitOrderEvent(const oms::OrderEventCommit&) override {
    return true;
  }

  bool SettleTrade(const oms::TradeSettlementRequest&) override {
    return true;
  }
};

trading::MatchEvent MakeEvent(std::uint64_t value) {
  return trading::OrderAckEvent{
      .req_id = value,
      .order_id = value,
      .account_id = 1,
      .symbol_id = 1,
      .side = trading::Side::kBuy,
      .order_type = trading::OrderType::kLimit,
      .price = 10'000,
      .qty = 100,
      .timestamp_ns = value,
  };
}

struct SampleSet {
  std::vector<std::uint64_t> enqueue_ns;
  std::vector<std::uint64_t> wait_pop_ns;
};

struct RunResult {
  double events_per_second{0};
  std::uint64_t enqueue_p50_ns{0};
  std::uint64_t enqueue_p99_ns{0};
  std::uint64_t enqueue_max_ns{0};
  std::uint64_t pop_p50_ns{0};
  std::uint64_t pop_p99_ns{0};
  std::uint64_t pop_max_ns{0};
};

std::uint64_t ElapsedNs(std::chrono::steady_clock::time_point started) {
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now() - started)
          .count());
}

std::uint64_t Percentile(std::vector<std::uint64_t>& values,
                         std::size_t denominator) {
  std::sort(values.begin(), values.end());
  const std::size_t index =
      (values.size() - 1) * denominator / 100;
  return values[index];
}

RunResult RunOnce(std::size_t event_count, std::size_t queue_capacity) {
  NoopTransactionSink transaction;
  oms::ReportDispatcher dispatcher(transaction, queue_capacity);
  std::barrier phases(3);
  std::chrono::steady_clock::time_point started;
  SampleSet samples;
  samples.enqueue_ns.resize(event_count);
  samples.wait_pop_ns.resize(event_count);
  bool failed = false;

  std::jthread producer([&] {
    phases.arrive_and_wait();
    phases.arrive_and_wait();
    for (std::size_t index = 0; index < event_count; ++index) {
      const auto operation_started = std::chrono::steady_clock::now();
      dispatcher.Enqueue(MakeEvent(index + 1));
      samples.enqueue_ns[index] = ElapsedNs(operation_started);
    }
  });
  std::jthread consumer([&](std::stop_token) {
    phases.arrive_and_wait();
    phases.arrive_and_wait();
    for (std::size_t index = 0; index < event_count; ++index) {
      const auto operation_started = std::chrono::steady_clock::now();
      const std::optional<trading::MatchEvent> event =
          dispatcher.WaitPop(std::stop_token{});
      samples.wait_pop_ns[index] = ElapsedNs(operation_started);
      if (!event.has_value()) {
        failed = true;
        return;
      }
      const auto* ack = std::get_if<trading::OrderAckEvent>(&*event);
      if (ack == nullptr || ack->req_id != index + 1) {
        failed = true;
        return;
      }
    }
  });

  phases.arrive_and_wait();
  started = std::chrono::steady_clock::now();
  phases.arrive_and_wait();
  consumer.join();
  producer.join();
  const std::uint64_t elapsed_ns = ElapsedNs(started);
  if (failed) {
    std::cerr << "report dispatcher benchmark event mismatch\n";
    std::exit(1);
  }

  return {
      .events_per_second =
          static_cast<double>(event_count) * 1'000'000'000.0 /
          static_cast<double>(elapsed_ns),
      .enqueue_p50_ns =
          Percentile(samples.enqueue_ns, 50),
      .enqueue_p99_ns =
          Percentile(samples.enqueue_ns, 99),
      .enqueue_max_ns =
          Percentile(samples.enqueue_ns, 100),
      .pop_p50_ns =
          Percentile(samples.wait_pop_ns, 50),
      .pop_p99_ns =
          Percentile(samples.wait_pop_ns, 99),
      .pop_max_ns =
          Percentile(samples.wait_pop_ns, 100),
  };
}

std::size_t ParsePositive(std::string_view text,
                          std::string_view field_name) {
  std::size_t parsed = 0;
  const auto [end, error] =
      std::from_chars(text.data(), text.data() + text.size(), parsed);
  if (error != std::errc{} || end != text.data() + text.size() ||
      parsed == 0) {
    std::cerr << field_name << " 必须为正整数\n";
    std::exit(2);
  }
  return parsed;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc != 1 && argc != 3) {
    std::cerr << "Usage: report_dispatcher_bench [events capacity]\n";
    return 2;
  }

  const std::size_t event_count =
      argc == 3 ? ParsePositive(argv[1], "events")
                : kDefaultEventCount;
  const std::size_t queue_capacity =
      argc == 3 ? ParsePositive(argv[2], "capacity")
                : kDefaultQueueCapacity;

  static_cast<void>(
      RunOnce(kWarmupEventCount, queue_capacity));
  const RunResult result = RunOnce(event_count, queue_capacity);

  std::cout << "events," << event_count << "\n";
  std::cout << "capacity," << queue_capacity << "\n";
  std::cout << "events_per_second," << result.events_per_second << "\n";
  std::cout << "enqueue_p50_ns," << result.enqueue_p50_ns << "\n";
  std::cout << "enqueue_p99_ns," << result.enqueue_p99_ns << "\n";
  std::cout << "enqueue_max_ns," << result.enqueue_max_ns << "\n";
  std::cout << "pop_p50_ns," << result.pop_p50_ns << "\n";
  std::cout << "pop_p99_ns," << result.pop_p99_ns << "\n";
  std::cout << "pop_max_ns," << result.pop_max_ns << "\n";
}
