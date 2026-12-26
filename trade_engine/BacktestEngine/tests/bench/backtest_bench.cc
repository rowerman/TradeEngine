#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <sys/resource.h>
#include <utility>
#include <variant>
#include <vector>

#include "backtest/dataset.h"
#include "backtest/events.h"
#include "backtest/parameter_sweep.h"
#include "l2_queue_matcher.h"
#include "trading_common/fixed_point.h"
#include "trading_common/types.h"

namespace {

using backtest::BookSnapshotEvent;
using backtest::Event;
using backtest::EventPriority;
using backtest::ImmutableDatasetFeed;
using backtest::ImmutableMarketDataset;
using backtest::L2QueueMatcher;
using backtest::SweepConfig;
using backtest::SweepTaskContext;
using backtest::TradeTickEvent;
using backtest::TimestampNs;
using trading::OrderId;
using trading::OrderType;
using trading::Price;
using trading::Qty;
using trading::Side;
using trading::SymbolId;
using trading::ToFixedPrice;

constexpr std::size_t kDatasetTicks = 1'000'000;
constexpr std::size_t kSweepParams = 16;
constexpr std::size_t kSweepTicksPerParam = 200'000;
constexpr std::uint64_t kGoldenGamma = 0x9E3779B97F4A7C15ULL;
constexpr SymbolId kSymbol = 1;

std::uint64_t SplitMix64(std::uint64_t& state) noexcept {
  state += kGoldenGamma;
  std::uint64_t z = state;
  z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
  z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
  return z ^ (z >> 31);
}

std::uint64_t Mix(std::uint64_t state, std::uint64_t value) noexcept {
  state ^= value + kGoldenGamma + (state << 6) + (state >> 2);
  return state;
}

double ElapsedMs(std::chrono::steady_clock::time_point start) noexcept {
  const auto elapsed = std::chrono::steady_clock::now() - start;
  return std::chrono::duration<double, std::milli>(elapsed).count();
}

ImmutableMarketDataset MakeDataset(std::size_t count, Price base_price) {
  std::vector<Event> events;
  events.reserve(count);
  std::uint64_t rng = 0x123456789ABCDEF0ULL;
  for (std::size_t i = 0; i < count; ++i) {
    TradeTickEvent tick;
    tick.symbol = kSymbol;
    tick.ts_ns =
        static_cast<TimestampNs>(1'000'000 + i * 100);
    tick.price = base_price + static_cast<Price>(SplitMix64(rng) % 5);
    tick.qty = 1 + static_cast<Qty>(SplitMix64(rng) % 1000);
    tick.aggressor_side =
        (SplitMix64(rng) & 1U) != 0 ? Side::kBuy : Side::kSell;

    Event event;
    event.ts_ns = tick.ts_ns;
    event.priority = EventPriority::kMarketTick;
    event.payload = tick;
    events.push_back(event);
  }
  return ImmutableMarketDataset(std::move(events));
}

void SeedRestingMaker(L2QueueMatcher* matcher, Price limit_price,
                      OrderId order_id) {
  BookSnapshotEvent book;
  book.symbol = kSymbol;
  book.bid_count = 1;
  book.bids[0].price = limit_price;
  book.bids[0].qty = 500;
  matcher->ProcessNewOrder(order_id, kSymbol, Side::kBuy, OrderType::kLimit,
                           limit_price, 1000, book);
}

}  // namespace

int main() {
  const Price base_price = ToFixedPrice(10.0);
  // Maker sits below every generated trade, so it stays resting for the
  // whole replay and every OnTrade call exercises realistic engine overhead.
  const Price maker_price = base_price - 10;

  ImmutableMarketDataset dataset = MakeDataset(kDatasetTicks, base_price);
  const std::size_t event_size = sizeof(Event);
  const double dataset_mib =
      static_cast<double>(dataset.Size() * event_size) /
      (1024.0 * 1024.0);

  std::printf("Dataset events: %zu\n", dataset.Size());
  std::printf("sizeof(Event): %zu bytes\n", event_size);
  std::printf("Dataset memory: %.2f MiB (Size * sizeof(Event))\n",
              dataset_mib);

  // Single-core replay through feed + L2QueueMatcher::OnTrade.
  L2QueueMatcher replay_matcher;
  SeedRestingMaker(&replay_matcher, maker_price, 1);
  ImmutableDatasetFeed replay_feed = dataset.CreateFeed();
  Event event{};
  std::uint64_t replay_checksum = 0xC0FFEE123456789ULL;
  std::uint64_t replay_fills = 0;
  std::uint64_t replay_count = 0;

  const auto replay_start = std::chrono::steady_clock::now();
  while (replay_feed.Next(&event)) {
    const auto& tick = std::get<TradeTickEvent>(event.payload);
    const std::vector<backtest::L2Fill> fills =
        replay_matcher.OnTrade(tick);
    replay_fills += fills.size();
    replay_checksum =
        Mix(replay_checksum,
            static_cast<std::uint64_t>(tick.price) ^
                static_cast<std::uint64_t>(tick.qty) ^ fills.size());
    ++replay_count;
  }
  const double replay_ms = ElapsedMs(replay_start);
  const double replay_sec = replay_ms / 1000.0;
  const double replay_tps =
      replay_sec > 0.0 ? static_cast<double>(replay_count) / replay_sec : 0.0;
  const bool resting_alive = replay_matcher.FindOrder(1) != nullptr;

  std::printf(
      "Single-core replay: %.3f ms, %.2f M ticks/sec (%.0f ticks/sec), "
      "events=%llu fills=%llu resting_alive=%s checksum=0x%016llX\n",
      replay_ms, replay_tps / 1e6, replay_tps,
      static_cast<unsigned long long>(replay_count),
      static_cast<unsigned long long>(replay_fills),
      resting_alive ? "yes" : "no",
      static_cast<unsigned long long>(replay_checksum));

  // Raw zero-copy feed scan throughput.
  ImmutableDatasetFeed raw_feed = dataset.CreateFeed();
  std::uint64_t raw_checksum = 0xFEEDFACECAFEBEEFULL;
  std::uint64_t raw_count = 0;
  const auto raw_start = std::chrono::steady_clock::now();
  while (raw_feed.Next(&event)) {
    const auto& tick = std::get<TradeTickEvent>(event.payload);
    raw_checksum =
        Mix(raw_checksum, event.ts_ns ^
                              static_cast<std::uint64_t>(tick.price));
    ++raw_count;
  }
  const double raw_ms = ElapsedMs(raw_start);
  const double raw_sec = raw_ms / 1000.0;
  const double raw_tps =
      raw_sec > 0.0 ? static_cast<double>(raw_count) / raw_sec : 0.0;
  std::printf(
      "Raw feed Next scan: %.3f ms, %.2f M ticks/sec (%.0f ticks/sec), "
      "events=%llu checksum=0x%016llX\n",
      raw_ms, raw_tps / 1e6, raw_tps,
      static_cast<unsigned long long>(raw_count),
      static_cast<unsigned long long>(raw_checksum));

  // 4-core RunParameterSweep speedup over a uniform deterministic workload.
  std::vector<int> params(kSweepParams);
  for (std::size_t i = 0; i < kSweepParams; ++i) {
    params[i] = static_cast<int>(i);
  }
  auto sweep_runner = [base_price](const SweepTaskContext& ctx,
                                   int param) -> std::uint64_t {
    L2QueueMatcher matcher;
    const Price limit =
        base_price - 10 - static_cast<Price>(param);
    SeedRestingMaker(&matcher, limit, 100 + static_cast<OrderId>(param));
    ImmutableDatasetFeed feed(ctx.dataset);
    Event ev{};
    std::uint64_t checksum =
        Mix(0xA5A55A5A0F0F1E1EULL,
            ctx.seed ^ static_cast<std::uint64_t>(param));
    std::size_t processed = 0;
    while (processed < kSweepTicksPerParam && feed.Next(&ev)) {
      const auto& tick = std::get<TradeTickEvent>(ev.payload);
      const std::vector<backtest::L2Fill> fills = matcher.OnTrade(tick);
      checksum =
          Mix(checksum,
              static_cast<std::uint64_t>(tick.price) +
                  static_cast<std::uint64_t>(tick.qty) + fills.size());
      ++processed;
    }
    return checksum;
  };

  const SweepConfig serial_config{1, 0x5EEDULL};
  const SweepConfig parallel_config{4, 0x5EEDULL};

  const auto sweep_serial_start = std::chrono::steady_clock::now();
  const std::vector<std::uint64_t> serial_results =
      backtest::RunParameterSweep<int, std::uint64_t>(
          dataset, params, serial_config, sweep_runner);
  const double sweep_serial_ms = ElapsedMs(sweep_serial_start);

  const auto sweep_parallel_start = std::chrono::steady_clock::now();
  const std::vector<std::uint64_t> parallel_results =
      backtest::RunParameterSweep<int, std::uint64_t>(
          dataset, params, parallel_config, sweep_runner);
  const double sweep_parallel_ms = ElapsedMs(sweep_parallel_start);

  bool checksums_match = serial_results.size() == parallel_results.size();
  std::uint64_t serial_combined = 1;
  std::uint64_t parallel_combined = 1;
  for (std::size_t i = 0; i < serial_results.size(); ++i) {
    if (i < parallel_results.size() &&
        serial_results[i] != parallel_results[i]) {
      checksums_match = false;
    }
    serial_combined = Mix(serial_combined, serial_results[i]);
    if (i < parallel_results.size()) {
      parallel_combined = Mix(parallel_combined, parallel_results[i]);
    }
  }
  const double speedup =
      sweep_parallel_ms > 0.0 ? sweep_serial_ms / sweep_parallel_ms : 0.0;

  std::printf(
      "ParameterSweep (16 params x %zu ticks): serial=%.3f ms, "
      "4-thread=%.3f ms, speedup=%.2fx, checksums_match=%s, "
      "combined=0x%016llX/0x%016llX\n",
      kSweepTicksPerParam, sweep_serial_ms, sweep_parallel_ms, speedup,
      checksums_match ? "yes" : "NO",
      static_cast<unsigned long long>(serial_combined),
      static_cast<unsigned long long>(parallel_combined));

  struct rusage usage {};
  if (getrusage(RUSAGE_SELF, &usage) == 0) {
#ifdef __APPLE__
    const double rss_mib =
        static_cast<double>(usage.ru_maxrss) / (1024.0 * 1024.0);
    const char* rss_unit = "bytes";
#else
    const double rss_mib =
        static_cast<double>(usage.ru_maxrss) / 1024.0;
    const char* rss_unit = "KiB";
#endif
    std::printf("Peak RSS: %.2f MiB (ru_maxrss=%ld %s)\n", rss_mib,
                usage.ru_maxrss, rss_unit);
  } else {
    std::printf("Peak RSS: unavailable\n");
  }

  if (!checksums_match) {
    std::fprintf(stderr,
                 "benchmark failure: serial/parallel checksum mismatch\n");
    return 1;
  }
  if (!resting_alive || replay_count != dataset.Size()) {
    std::fprintf(stderr,
                 "benchmark failure: resting_alive=%s replay_count=%llu "
                 "expected=%zu\n",
                 resting_alive ? "yes" : "no",
                 static_cast<unsigned long long>(replay_count),
                 dataset.Size());
    return 1;
  }
  return 0;
}
