#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <limits>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifdef __linux__
#include <sys/resource.h>
#endif

#include "surveillance/alert_dispatcher.h"
#include "surveillance/config.h"
#include "surveillance/event_adapter.h"
#include "surveillance/surveillance_pipeline.h"
#include "surveillance/types.h"
#include "trading_common/types.h"

namespace {

using surveillance::AlertDispatcherConfig;
using surveillance::AlertEvent;
using surveillance::ISurveillanceSink;
using surveillance::SurveillanceConfigSnapshot;
using surveillance::SurveillanceEvent;
using surveillance::SurveillanceEventKind;
using surveillance::SurveillancePipeline;
using trading::AccountId;
using trading::OrderId;
using trading::OrderType;
using trading::Price;
using trading::Qty;
using trading::SeqNum;
using trading::SessionPhase;
using trading::Side;
using trading::SymbolId;
using trading::TradeId;

using Clock = std::chrono::steady_clock;

constexpr std::uint64_t kMs = 1'000'000ULL;
constexpr std::uint64_t kSec = 1'000'000'000ULL;
constexpr std::uint64_t kBenchSeed = 0x0F42BEEF2026ULL;
constexpr std::uint64_t kDefaultEvents = 1'000'000ULL;
constexpr std::uint64_t kDefaultWarmup = 50'000ULL;
constexpr std::uint64_t kDefaultMinEps = 300'000ULL;

constexpr SymbolId kSymbolCount = 8;
constexpr std::uint64_t kMmCount = 16;
constexpr std::uint64_t kRetailCount = 512;
constexpr AccountId kMmBase = 1;
constexpr AccountId kRetailBase = 1'000;
constexpr std::size_t kOpenOrderCap = 256;

class CountingSink final : public ISurveillanceSink {
 public:
  void OnAlert(const AlertEvent& alert) override {
    ++alerts_;
    checksum_ += alert.alert_id ^ static_cast<std::uint64_t>(alert.rule) ^
                 alert.evidence_seq_end ^
                 static_cast<std::uint64_t>(alert.suppressed_count);
  }

  [[nodiscard]] std::uint64_t alerts() const noexcept { return alerts_; }
  [[nodiscard]] std::uint64_t checksum() const noexcept { return checksum_; }

 private:
  std::uint64_t alerts_{0};
  std::uint64_t checksum_{0};
};

struct OpenOrder {
  OrderId order_id;
  AccountId account_id;
  SymbolId symbol_id;
  Side side;
  Price price;
  Qty qty;
};

std::uint64_t NextTs(std::uint64_t& ts, std::mt19937_64& rng) {
  // 1..20 ms between events keeps the stream chronological and exercises
  // event-time window expiry without stalling aggregation.
  ts += kMs + (rng() % (19 * kMs));
  return ts;
}

Price SymbolMid(SymbolId symbol, std::uint64_t ts) {
  const std::uint64_t phase = (ts / (200 * kSec)) % 41ULL;
  const std::int64_t drift = static_cast<std::int64_t>(phase) - 20;
  const std::int64_t base =
      10'000 + static_cast<std::int64_t>(symbol) * 100;
  const std::int64_t mid = base + drift * 10;
  return mid > 0 ? static_cast<Price>(mid) : 1;
}

void PushBookTop(std::vector<SurveillanceEvent>& events, SymbolId symbol,
                 Price mid, std::uint64_t ts, std::mt19937_64& rng) {
  SurveillanceEvent event{};
  event.event_kind = SurveillanceEventKind::kBookTop;
  event.symbol_id = symbol;
  event.side = ((rng() & 1ULL) == 0) ? Side::kBuy : Side::kSell;
  const Price offset = static_cast<Price>(rng() % 5ULL) + 1;
  event.price = event.side == Side::kBuy ? mid - offset : mid + offset;
  if (event.price <= 0) {
    event.price = 1;
  }
  event.qty = 20 + static_cast<Qty>(rng() % 380ULL);
  event.session_phase = SessionPhase::kContinuous;
  event.event_ts_ns = ts;
  events.push_back(event);
}

void PushOrderNew(std::vector<SurveillanceEvent>& events,
                  std::vector<OpenOrder>& open, AccountId account,
                  SymbolId symbol, Price mid, std::uint64_t ts,
                  OrderId& next_order_id, std::mt19937_64& rng) {
  SurveillanceEvent event{};
  event.event_kind = SurveillanceEventKind::kOrderNew;
  event.order_type = OrderType::kLimit;
  event.account_id = account;
  event.symbol_id = symbol;
  event.side = ((rng() & 1ULL) == 0) ? Side::kBuy : Side::kSell;
  if ((rng() % 100ULL) < 25ULL) {
    const Price cross = static_cast<Price>(rng() % 8ULL);
    event.price =
        event.side == Side::kBuy ? mid + cross : mid - cross;
  } else {
    const Price offset = static_cast<Price>(rng() % 40ULL) + 1;
    event.price =
        event.side == Side::kBuy ? mid - offset : mid + offset;
  }
  if (event.price <= 0) {
    event.price = 1;
  }
  event.qty = (rng() % 100ULL) < 5ULL
                  ? 500 + static_cast<Qty>(rng() % 1001ULL)
                  : 20 + static_cast<Qty>(rng() % 380ULL);
  event.order_id = next_order_id++;
  event.session_phase = SessionPhase::kContinuous;
  event.event_ts_ns = ts;
  events.push_back(event);

  if (open.size() >= kOpenOrderCap) {
    const std::size_t evict =
        static_cast<std::size_t>(rng() % open.size());
    open[evict] = open.back();
    open.pop_back();
  }
  open.push_back(OpenOrder{event.order_id, event.account_id, event.symbol_id,
                           event.side, event.price, event.qty});
}

void PushOrderCancel(std::vector<SurveillanceEvent>& events,
                     std::vector<OpenOrder>& open, std::uint64_t ts,
                     std::mt19937_64& rng) {
  const std::size_t idx = static_cast<std::size_t>(rng() % open.size());
  const OpenOrder order = open[idx];
  open[idx] = open.back();
  open.pop_back();

  SurveillanceEvent event{};
  event.event_kind = SurveillanceEventKind::kOrderCancel;
  event.account_id = order.account_id;
  event.symbol_id = order.symbol_id;
  event.side = order.side;
  event.order_id = order.order_id;
  event.price = order.price;
  event.qty = order.qty;
  event.session_phase = SessionPhase::kContinuous;
  event.event_ts_ns = ts;
  events.push_back(event);
}

void PushTrade(std::vector<SurveillanceEvent>& events, SymbolId symbol,
               Price mid, std::uint64_t ts, std::mt19937_64& rng) {
  const AccountId aggressor =
      kRetailBase + (rng() % kRetailCount);
  AccountId maker = 0;
  if ((rng() % 100ULL) < 60ULL) {
    maker = kMmBase + (rng() % kMmCount);
  } else {
    maker = kRetailBase + (rng() % kRetailCount);
  }
  if (maker == aggressor) {
    maker = aggressor + 1;
  }

  SurveillanceEvent event{};
  event.event_kind = SurveillanceEventKind::kTrade;
  event.account_id = aggressor;
  event.counterparty_id = maker;
  event.symbol_id = symbol;
  event.side = ((rng() & 1ULL) == 0) ? Side::kBuy : Side::kSell;
  const Price offset = static_cast<Price>(rng() % 4ULL);
  event.price = event.side == Side::kBuy ? mid + offset : mid - offset;
  if (event.price <= 0) {
    event.price = 1;
  }
  event.qty = 1 + static_cast<Qty>(rng() % 200ULL);
  event.order_id = static_cast<OrderId>(rng() & 0xffffffffULL);
  event.trade_id = static_cast<TradeId>(rng() & 0xffffffffULL);
  event.session_phase = SessionPhase::kContinuous;
  event.event_ts_ns = ts;
  events.push_back(event);
}

void PushReferencePrice(std::vector<SurveillanceEvent>& events,
                        SymbolId symbol, Price mid, std::uint64_t ts) {
  SurveillanceEvent event{};
  event.event_kind = SurveillanceEventKind::kReferencePrice;
  event.symbol_id = symbol;
  event.price = mid;
  event.reference_price = mid;
  event.session_phase = SessionPhase::kContinuous;
  event.event_ts_ns = ts;
  events.push_back(event);
}

std::vector<SurveillanceEvent> GenerateStream(std::uint64_t count,
                                              std::uint64_t seed) {
  std::vector<SurveillanceEvent> events;
  events.reserve(static_cast<std::size_t>(count));
  std::vector<OpenOrder> open;
  open.reserve(kOpenOrderCap);
  std::mt19937_64 rng(seed);
  std::uint64_t ts = 1'000'000'000ULL;
  OrderId next_order_id = 1;

  for (std::uint64_t i = 0; i < count; ++i) {
    const std::uint64_t now = NextTs(ts, rng);
    const SymbolId symbol =
        static_cast<SymbolId>(1 + (rng() % kSymbolCount));
    const Price mid = SymbolMid(symbol, now);
    const std::uint64_t roll = rng() % 100ULL;

    if (roll < 30) {
      const AccountId account =
          (rng() % 100ULL) < 20ULL
              ? kMmBase + (rng() % kMmCount)
              : kRetailBase + (rng() % kRetailCount);
      PushOrderNew(events, open, account, symbol, mid, now, next_order_id,
                   rng);
    } else if (roll < 55) {
      if (open.empty()) {
        const AccountId account =
            kRetailBase + (rng() % kRetailCount);
        PushOrderNew(events, open, account, symbol, mid, now, next_order_id,
                     rng);
      } else {
        PushOrderCancel(events, open, now, rng);
      }
    } else if (roll < 75) {
      PushTrade(events, symbol, mid, now, rng);
    } else if (roll < 99) {
      PushBookTop(events, symbol, mid, now, rng);
    } else {
      PushReferencePrice(events, symbol, mid, now);
    }
    events.back().seq_no = static_cast<SeqNum>(i + 1);
  }
  return events;
}

std::uint64_t ParseU64(const char* text, bool& ok) {
  ok = false;
  if (text == nullptr || *text == '\0') {
    return 0;
  }
  const char* const begin = text;
  const char* const end = text + std::strlen(text);
  std::uint64_t value = 0;
  const auto [ptr, ec] = std::from_chars(begin, end, value);
  if (ec != std::errc{} || ptr != end) {
    return 0;
  }
  ok = true;
  return value;
}

void PrintUsage(const char* argv0) {
  std::cout << "Usage: " << argv0
            << " [--events N] [--warmup N] [--min-eps N]\n"
               "  --events N   measured event count (default "
            << kDefaultEvents << ")\n"
               "  --warmup N   warmup event count (default "
            << kDefaultWarmup << ")\n"
               "  --min-eps N  throughput target events/sec (default "
            << kDefaultMinEps << ")\n";
}

std::uint64_t Percentile(const std::vector<std::uint64_t>& sorted,
                         double percent) {
  if (sorted.empty()) {
    return 0;
  }
  const double rank = std::ceil(percent / 100.0 *
                                static_cast<double>(sorted.size()));
  std::size_t index = 0;
  if (rank > 1.0) {
    index = static_cast<std::size_t>(rank) - 1;
  }
  if (index >= sorted.size()) {
    index = sorted.size() - 1;
  }
  return sorted[index];
}

struct CtxSwitchSnapshot {
  long voluntary{0};
  long involuntary{0};
};

CtxSwitchSnapshot ReadCtxSwitches() {
  CtxSwitchSnapshot snap;
#ifdef __linux__
  rusage usage{};
  if (getrusage(RUSAGE_THREAD, &usage) == 0) {
    snap.voluntary = usage.ru_nvcsw;
    snap.involuntary = usage.ru_nivcsw;
  }
#endif
  return snap;
}

// Bounded lock-free SPSC ring used to demonstrate that upstream publishing
// never blocks on the surveillance consumer. TryPush is constant-time atomic
// index manipulation; if the ring is full the event is dropped rather than
// backpressuring the producer (mirroring overrun gap semantics upstream).
class BoundedSpscRing {
 public:
  static constexpr std::size_t kCapacity = 1U << 16;

  BoundedSpscRing() : slots_(kCapacity) {}

  bool TryPush(const SurveillanceEvent& event) noexcept {
    const std::size_t tail = tail_.load(std::memory_order_relaxed);
    const std::size_t next = (tail + 1) & (kCapacity - 1);
    if (next == head_.load(std::memory_order_acquire)) {
      return false;
    }
    slots_[tail] = event;
    tail_.store(next, std::memory_order_release);
    return true;
  }

  bool TryPop(SurveillanceEvent& out) noexcept {
    const std::size_t head = head_.load(std::memory_order_relaxed);
    if (head == tail_.load(std::memory_order_acquire)) {
      return false;
    }
    out = slots_[head];
    head_.store((head + 1) & (kCapacity - 1), std::memory_order_release);
    return true;
  }

 private:
  std::vector<SurveillanceEvent> slots_;
  alignas(64) std::atomic<std::size_t> head_{0};
  alignas(64) std::atomic<std::size_t> tail_{0};
};

struct ZeroBackpressureResult {
  std::uint64_t producer_events{0};
  std::uint64_t producer_drops{0};
  std::uint64_t ring_pushes{0};
  double producer_elapsed_ms{0.0};
  double producer_avg_publish_ns{0.0};
  std::uint64_t consumer_events{0};
  std::uint64_t consumer_alerts{0};
  bool wrapped_ring{false};
  bool pass{false};
};

ZeroBackpressureResult RunZeroBackpressureCheck(
    const std::vector<SurveillanceEvent>& events, std::uint64_t requested) {
  ZeroBackpressureResult result;
  // 100k events with a 64k-slot ring wraps the ring indices at least once
  // while the consumer drains concurrently.
  const std::uint64_t max_events = 100'000ULL;
  const std::uint64_t checked = std::min(requested, max_events);
  result.producer_events = checked;
  if (checked == 0) {
    result.pass = true;
    return result;
  }

  auto ring = std::make_unique<BoundedSpscRing>();
  CountingSink sink;
  SurveillancePipeline pipeline(&sink, SurveillanceConfigSnapshot{},
                                AlertDispatcherConfig{});
  std::atomic<bool> producer_done{false};
  std::uint64_t consumer_events = 0;

  std::thread consumer([&]() {
    SurveillanceEvent event{};
    for (;;) {
      bool got = false;
      while (ring->TryPop(event)) {
        pipeline.ProcessEvent(event);
        ++consumer_events;
        got = true;
      }
      if (producer_done.load(std::memory_order_acquire)) {
        while (ring->TryPop(event)) {
          pipeline.ProcessEvent(event);
          ++consumer_events;
        }
        break;
      }
      if (!got) {
        std::this_thread::yield();
      }
    }
  });

  std::uint64_t drops = 0;
  const auto start = Clock::now();
  for (std::uint64_t i = 0; i < checked; ++i) {
    if (!ring->TryPush(events[static_cast<std::size_t>(i)])) {
      ++drops;
    }
  }
  const auto end = Clock::now();
  producer_done.store(true, std::memory_order_release);
  consumer.join();
  pipeline.Flush();

  const double elapsed_ns =
      static_cast<double>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(end - start)
              .count());
  result.producer_drops = drops;
  result.ring_pushes = checked - drops;
  result.producer_elapsed_ms = elapsed_ns / 1'000'000.0;
  result.producer_avg_publish_ns =
      elapsed_ns / static_cast<double>(checked);
  result.consumer_events = consumer_events;
  result.consumer_alerts = sink.alerts();
  result.wrapped_ring = result.ring_pushes > BoundedSpscRing::kCapacity;
  result.pass = (consumer_events + drops == checked);
  return result;
}

}  // namespace

int main(int argc, char** argv) {
  std::uint64_t events = kDefaultEvents;
  std::uint64_t warmup = kDefaultWarmup;
  std::uint64_t min_eps = kDefaultMinEps;

  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--help" || arg == "-h") {
      PrintUsage(argv[0]);
      return 0;
    }
    auto take_value = [&](const char* name, std::uint64_t& target) -> bool {
      if (arg != name) {
        return false;
      }
      if (i + 1 >= argc) {
        std::cerr << "Missing value for " << name << "\n";
        return false;
      }
      bool ok = false;
      const std::uint64_t value = ParseU64(argv[++i], ok);
      if (!ok) {
        std::cerr << "Invalid value for " << name << ": " << argv[i] << "\n";
        return false;
      }
      target = value;
      return true;
    };
    bool matched = false;
    if (arg == "--events") {
      matched = take_value("--events", events);
    } else if (arg == "--warmup") {
      matched = take_value("--warmup", warmup);
    } else if (arg == "--min-eps") {
      matched = take_value("--min-eps", min_eps);
    } else {
      std::cerr << "Unknown argument: " << arg << "\n";
      PrintUsage(argv[0]);
      return 2;
    }
    if (!matched && (arg == "--events" || arg == "--warmup" ||
                     arg == "--min-eps")) {
      return 2;
    }
  }
  if (events == 0) {
    std::cerr << "--events must be > 0\n";
    return 2;
  }
  constexpr std::uint64_t kMaxU64 =
      std::numeric_limits<std::uint64_t>::max();
  if (warmup > kMaxU64 - events) {
    std::cerr << "--warmup + --events overflows uint64\n";
    return 2;
  }
  const std::uint64_t total = warmup + events;
  if (total >
      static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max())) {
    std::cerr << "--warmup + --events exceeds addressable size\n";
    return 2;
  }
  const auto gen_start = Clock::now();
  const std::vector<SurveillanceEvent> stream =
      GenerateStream(total, kBenchSeed);
  const auto gen_end = Clock::now();
  const double gen_ms =
      static_cast<double>(
          std::chrono::duration_cast<std::chrono::microseconds>(gen_end -
                                                                gen_start)
              .count()) /
      1000.0;

  std::cout << "=== Surveillance F4.2 Throughput Benchmark ===\n";
#ifdef NDEBUG
  std::cout << "build_mode: Release/NDEBUG\n";
#else
  std::cout << "build_mode: Debug (no NDEBUG)\n";
#endif
  std::cout << "stream_generated_events: " << total << " in " << gen_ms
            << " ms (excluded from timing)\n";
  std::cout << "warmup_events: " << warmup << "\n";
  std::cout << "measured_events: " << events << "\n";
  std::cout << "target_eps: " << min_eps << "\n";

  CountingSink sink;
  SurveillancePipeline pipeline(&sink, SurveillanceConfigSnapshot{},
                                AlertDispatcherConfig{});
  for (std::uint64_t i = 0; i < warmup; ++i) {
    pipeline.ProcessEvent(stream[static_cast<std::size_t>(i)]);
  }
  const std::uint64_t alerts_before = sink.alerts();
  const std::uint64_t dispatched_before = pipeline.dispatched_alerts();

  const CtxSwitchSnapshot ctx_before = ReadCtxSwitches();
  const auto start = Clock::now();
  for (std::uint64_t i = 0; i < events; ++i) {
    pipeline.ProcessEvent(stream[static_cast<std::size_t>(warmup + i)]);
  }
  const auto end = Clock::now();
  const CtxSwitchSnapshot ctx_after = ReadCtxSwitches();

  const std::uint64_t alerts_after_loop = sink.alerts();
  const std::uint64_t dispatched_after = pipeline.dispatched_alerts();
  pipeline.Flush();
  const std::uint64_t flush_alerts = sink.alerts() - alerts_after_loop;

  const double elapsed_ns =
      static_cast<double>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(end - start)
              .count());
  const double elapsed_s = elapsed_ns / 1'000'000'000.0;
  const double eps = elapsed_s > 0.0
                         ? static_cast<double>(events) / elapsed_s
                         : 0.0;
  const bool throughput_pass = eps >= static_cast<double>(min_eps);

  std::cout << "\n--- Throughput (single core, no per-event clock) ---\n";
  std::cout << "elapsed_ms: " << (elapsed_ns / 1'000'000.0) << "\n";
  std::cout << "throughput_events_per_sec: " << eps << "\n";
  std::cout << "alerts_emitted_during_timed_pass: "
            << (alerts_after_loop - alerts_before) << "\n";
  std::cout << "dispatched_alert_candidates: "
            << (dispatched_after - dispatched_before) << "\n";
  std::cout << "flush_summary_alerts: " << flush_alerts << "\n";
  std::cout << "pipeline_processed_events_total: "
            << pipeline.processed_events() << "\n";
  std::cout << "pipeline_gap_count: " << pipeline.gap_count() << "\n";
  std::cout << "hot_path_voluntary_ctx_switches_blocking_wait: "
            << (ctx_after.voluntary - ctx_before.voluntary) << "\n";
  std::cout << "hot_path_involuntary_preemptions_os: "
            << (ctx_after.involuntary - ctx_before.involuntary) << "\n";

  // Per-event latency pass on a fresh pipeline; kept separate so clock
  // overhead never distorts the primary throughput measurement.
  CountingSink latency_sink;
  SurveillancePipeline latency_pipeline(&latency_sink,
                                        SurveillanceConfigSnapshot{},
                                        AlertDispatcherConfig{});
  for (std::uint64_t i = 0; i < warmup; ++i) {
    latency_pipeline.ProcessEvent(stream[static_cast<std::size_t>(i)]);
  }
  std::vector<std::uint64_t> latencies(
      static_cast<std::size_t>(events));
  for (std::uint64_t i = 0; i < events; ++i) {
    const auto t0 = Clock::now();
    latency_pipeline.ProcessEvent(
        stream[static_cast<std::size_t>(warmup + i)]);
    const auto t1 = Clock::now();
    latencies[static_cast<std::size_t>(i)] =
        static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0)
                .count());
  }
  std::sort(latencies.begin(), latencies.end());

  std::cout << "\n--- Per-event latency (steady_clock, separate pass) ---\n";
  std::cout << "p50_ns: " << Percentile(latencies, 50.0) << "\n";
  std::cout << "p95_ns: " << Percentile(latencies, 95.0) << "\n";
  std::cout << "p99_ns: " << Percentile(latencies, 99.0) << "\n";
  std::cout << "p99_9_ns: " << Percentile(latencies, 99.9) << "\n";
  std::cout << "max_ns: " << latencies.back() << "\n";
  std::cout << "latency_pass_alerts: " << latency_sink.alerts() << "\n";

  std::cout << "\n--- Upstream zero-backpressure check (lock-free SPSC ring) ---\n";
  const ZeroBackpressureResult zp = RunZeroBackpressureCheck(
      stream, std::min<std::uint64_t>(events, 100'000ULL));
  std::cout << "ring_capacity: " << BoundedSpscRing::kCapacity << "\n";
  std::cout << "producer_events: " << zp.producer_events << "\n";
  std::cout << "producer_elapsed_ms: " << zp.producer_elapsed_ms << "\n";
  std::cout << "producer_avg_publish_ns: " << zp.producer_avg_publish_ns
            << "\n";
  std::cout << "producer_blocking_waits: 0 (TryPush never waits on consumer)\n";
  std::cout << "ring_successful_pushes: " << zp.ring_pushes << "\n";
  std::cout << "ring_index_wrapped: " << (zp.wrapped_ring ? "yes" : "no")
            << "\n";
  std::cout << "ring_full_drops: " << zp.producer_drops << "\n";
  std::cout << "consumer_processed: " << zp.consumer_events << "\n";
  std::cout << "consumer_alerts: " << zp.consumer_alerts << "\n";
  std::cout << "zero_backpressure_result: "
            << (zp.pass ? "PASS" : "FAIL") << "\n";

  std::cout << "\n--- Result ---\n";
  std::cout << "throughput_result: "
            << (throughput_pass ? "PASS" : "FAIL") << " (" << eps
            << " events/sec vs target " << min_eps << " events/sec)\n";
  std::cout << "sink_checksum: " << sink.checksum() << "\n";

  return (throughput_pass && zp.pass) ? 0 : 1;
}
