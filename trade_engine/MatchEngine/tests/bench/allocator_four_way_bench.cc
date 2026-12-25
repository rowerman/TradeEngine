#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <memory>
#include <memory_resource>
#include <new>
#include <random>
#include <span>
#include <string_view>
#include <sys/resource.h>
#include <thread>
#include <type_traits>
#include <variant>
#include <vector>

#include "matchcore/book/order_book.h"
#include "matchcore/book/order_node.h"
#include "matchcore/book/pmr_pool.h"
#include "matchcore/book/tcmalloc_node_allocator.h"
#include "te/mem/pmr_resource.h"
#include "te/mem/tcmalloc_lite.h"

namespace {

using Clock = std::chrono::steady_clock;

constexpr std::size_t kOrderCapacity = 32'768;
constexpr std::size_t kMaxActiveTarget = 24'000;
constexpr std::size_t kDefaultCommands = 500'000;
constexpr std::size_t kWarmupCommands = 50'000;
constexpr std::size_t kDefaultRounds = 5;
constexpr std::array<std::size_t, 3> kDefaultThreadCounts{1, 4, 8};

static_assert(alignof(matchcore::OrderNode) <= alignof(std::max_align_t),
              "OrderNode alignment exceeds std::malloc guarantee");

// 基于 std::pmr::unsynchronized_pool_resource 的节点分配器（无异常）。
class PmrUnsyncPoolNodeAllocator {
 public:
  PmrUnsyncPoolNodeAllocator() noexcept = default;
  PmrUnsyncPoolNodeAllocator(const PmrUnsyncPoolNodeAllocator&) = delete;
  PmrUnsyncPoolNodeAllocator& operator=(const PmrUnsyncPoolNodeAllocator&) =
      delete;
  PmrUnsyncPoolNodeAllocator(PmrUnsyncPoolNodeAllocator&&) = delete;
  PmrUnsyncPoolNodeAllocator& operator=(PmrUnsyncPoolNodeAllocator&&) = delete;

  [[nodiscard]] matchcore::OrderNode* Acquire() noexcept {
    try {
      void* const mem = pool_.allocate(sizeof(matchcore::OrderNode),
                                       alignof(matchcore::OrderNode));
      if (mem == nullptr) {
        return nullptr;
      }
      return ::new (mem) matchcore::OrderNode();
    } catch (...) {
      return nullptr;
    }
  }

  void Release(matchcore::OrderNode* ptr) noexcept {
    if (ptr == nullptr) {
      return;
    }
    ptr->~OrderNode();
    pool_.deallocate(ptr, sizeof(matchcore::OrderNode),
                     alignof(matchcore::OrderNode));
  }

 private:
  std::pmr::unsynchronized_pool_resource pool_;
};

// 基于 glibc std::malloc / std::free 的节点分配器（无异常）。
class MallocOrderNodeAllocator {
 public:
  MallocOrderNodeAllocator() noexcept = default;

  [[nodiscard]] matchcore::OrderNode* Acquire() noexcept {
    void* const mem = std::malloc(sizeof(matchcore::OrderNode));
    if (mem == nullptr) {
      return nullptr;
    }
    return ::new (mem) matchcore::OrderNode();
  }

  void Release(matchcore::OrderNode* ptr) noexcept {
    if (ptr == nullptr) {
      return;
    }
    ptr->~OrderNode();
    std::free(ptr);
  }
};

static_assert(matchcore::OrderNodeAllocatorPolicy<
              matchcore::OrderPool<matchcore::OrderNode, kOrderCapacity>>);
static_assert(matchcore::OrderNodeAllocatorPolicy<PmrUnsyncPoolNodeAllocator>);
static_assert(matchcore::OrderNodeAllocatorPolicy<
              matchcore::TcMallocOrderNodeAllocator>);
static_assert(matchcore::OrderNodeAllocatorPolicy<MallocOrderNodeAllocator>);

enum class AllocatorId : std::size_t {
  kFixedPool = 0,
  kPmrUnsyncPool = 1,
  kTcMallocLite = 2,
  kGlibcMalloc = 3,
};

constexpr std::size_t kAllocatorCount = 4;

[[nodiscard]] constexpr std::string_view AllocatorName(AllocatorId id) noexcept {
  switch (id) {
    case AllocatorId::kFixedPool:
      return "FixedObjectPool+book_pmr";
    case AllocatorId::kPmrUnsyncPool:
      return "pmr::unsync_pool";
    case AllocatorId::kTcMallocLite:
      return "te::mem (TcMallocLite)";
    case AllocatorId::kGlibcMalloc:
      return "glibc malloc/free";
  }
  return "unknown";
}

[[nodiscard]] constexpr std::string_view AllocatorShortKey(
    AllocatorId id) noexcept {
  switch (id) {
    case AllocatorId::kFixedPool:
      return "fixed_pool";
    case AllocatorId::kPmrUnsyncPool:
      return "pmr_pool";
    case AllocatorId::kTcMallocLite:
      return "tcmalloc_lite";
    case AllocatorId::kGlibcMalloc:
      return "glibc_malloc";
  }
  return "unknown";
}

using FixedPoolBook = matchcore::OrderBook<
    kOrderCapacity, matchcore::OrderPool<matchcore::OrderNode, kOrderCapacity>,
    matchcore::PriceLevelLayout::kSparseOrdered>;
using PmrPoolBook =
    matchcore::OrderBook<kOrderCapacity, PmrUnsyncPoolNodeAllocator,
                         matchcore::PriceLevelLayout::kSparseOrdered>;
using TcMallocBook =
    matchcore::OrderBook<kOrderCapacity, matchcore::TcMallocOrderNodeAllocator,
                         matchcore::PriceLevelLayout::kSparseOrdered>;
using MallocBook =
    matchcore::OrderBook<kOrderCapacity, MallocOrderNodeAllocator,
                         matchcore::PriceLevelLayout::kSparseOrdered>;

[[nodiscard]] std::uint64_t MixHash(std::uint64_t h,
                                    std::uint64_t v) noexcept {
  v += 0x9e3779b97f4a7c15ULL;
  v = (v ^ (v >> 30U)) * 0xbf58476d1ce4e5b9ULL;
  v = (v ^ (v >> 27U)) * 0x94d049bb133111ebULL;
  v = v ^ (v >> 31U);
  h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6U) + (h >> 2U);
  return h;
}

struct Checksum {
  std::uint64_t acks{0};
  std::uint64_t trades{0};
  std::uint64_t cancels{0};
  std::uint64_t rejects{0};
  std::uint64_t deltas{0};
  std::uint64_t exec_qty{0};
  std::uint64_t active_orders{0};
  trading::Price best_bid{0};
  trading::Price best_ask{0};
  std::uint64_t hash{0x20261225ULL};

  bool operator==(const Checksum&) const noexcept = default;
};

struct ChecksumSink {
  Checksum sum;

  void OnMatchEvent(const trading::MatchEvent& event) noexcept {
    if (const auto* trade = std::get_if<trading::TradeEvent>(&event)) {
      ++sum.trades;
      sum.exec_qty += static_cast<std::uint64_t>(trade->exec_qty);
      sum.hash = MixHash(sum.hash, trade->trade_id);
      sum.hash = MixHash(sum.hash, static_cast<std::uint64_t>(trade->exec_price));
      sum.hash = MixHash(sum.hash, static_cast<std::uint64_t>(trade->exec_qty));
      sum.hash = MixHash(sum.hash, trade->maker_order_id);
      sum.hash = MixHash(sum.hash, trade->taker_order_id);
    } else if (const auto* canceled =
                   std::get_if<trading::OrderCanceledEvent>(&event)) {
      ++sum.cancels;
      sum.hash = MixHash(sum.hash, canceled->order_id);
      sum.hash =
          MixHash(sum.hash, static_cast<std::uint64_t>(canceled->canceled_qty));
    } else if (std::holds_alternative<trading::OrderAckEvent>(event)) {
      ++sum.acks;
    } else if (std::holds_alternative<trading::OrderRejectedEvent>(event)) {
      ++sum.rejects;
    }
  }

  void OnL2Delta(const trading::L2LevelDelta&) noexcept { ++sum.deltas; }
};

struct NullSink {
  std::uint64_t event_count{0};
  std::uint64_t delta_count{0};

  void OnMatchEvent(const trading::MatchEvent&) noexcept { ++event_count; }
  void OnL2Delta(const trading::L2LevelDelta&) noexcept { ++delta_count; }
};

trading::OrderCommand MakeNewOrder(trading::OrderId order_id,
                                   trading::Side side, trading::Price price,
                                   trading::Qty qty,
                                   std::uint64_t timestamp_ns) noexcept {
  return {
      .req_id = order_id,
      .cmd_type = trading::CmdType::kNewOrder,
      .side = side,
      .order_type = trading::OrderType::kLimit,
      .symbol_id = 1,
      .order_id = order_id,
      .account_id = 1000,
      .price = price,
      .qty = qty,
      .timestamp_ns = timestamp_ns,
  };
}

trading::OrderCommand MakeCancelOrder(trading::OrderId order_id,
                                      std::uint64_t req_id,
                                      std::uint64_t timestamp_ns) noexcept {
  return {
      .req_id = req_id,
      .cmd_type = trading::CmdType::kCancelOrder,
      .symbol_id = 1,
      .order_id = order_id,
      .account_id = 1000,
      .timestamp_ns = timestamp_ns,
  };
}

struct WorkloadBundle {
  std::vector<trading::OrderCommand> commands;
  Checksum expected;
  std::size_t bid_levels_end{0};
  std::size_t ask_levels_end{0};
  std::size_t new_order_cmds{0};
  std::size_t cancel_cmds{0};
};

// 使用固定随机种子和参考簿生成 100% 确定性、覆盖挂单/撤单/连续撮合的订单流。
WorkloadBundle GenerateWorkload(std::size_t command_count,
                                std::uint64_t seed) {
  WorkloadBundle bundle;
  bundle.commands.reserve(command_count);

  std::mt19937_64 rng(seed);
  std::uniform_int_distribution<int> action_dist(0, 99);
  std::uniform_int_distribution<int> side_dist(0, 1);
  std::uniform_int_distribution<int> drift_dist(-2, 2);
  std::uniform_int_distribution<trading::Price> passive_offset(1, 350);
  std::uniform_int_distribution<trading::Price> aggressive_offset(0, 25);
  std::uniform_int_distribution<trading::Qty> qty_dist(1, 40);

  auto ref_book = std::make_unique<MallocBook>(
      1, 1, std::pmr::new_delete_resource());
  ChecksumSink ref_sink;
  std::vector<trading::OrderId> cancel_candidates;
  cancel_candidates.reserve(command_count);

  trading::Price mid_price = 100'000;
  trading::OrderId next_order_id = 1;

  for (std::size_t step = 0; step < command_count; ++step) {
    mid_price = std::clamp<trading::Price>(
        mid_price + drift_dist(rng), 99'300, 100'700);

    const bool must_reduce = ref_book->ActiveOrderCount() >= kMaxActiveTarget;
    const int action = action_dist(rng);
    const bool try_cancel =
        must_reduce || (!cancel_candidates.empty() && action < 25);

    trading::OrderCommand cmd{};
    bool have_cancel = false;
    if (try_cancel) {
      while (!cancel_candidates.empty()) {
        const std::size_t pick =
            static_cast<std::size_t>(rng() % cancel_candidates.size());
        const trading::OrderId cancel_id = cancel_candidates[pick];
        cancel_candidates[pick] = cancel_candidates.back();
        cancel_candidates.pop_back();
        if (ref_book->ContainsOrder(cancel_id)) {
          cmd = MakeCancelOrder(
              cancel_id, static_cast<std::uint64_t>(100'000'000 + step),
              static_cast<std::uint64_t>(step + 1));
          have_cancel = true;
          ++bundle.cancel_cmds;
          break;
        }
        if (!must_reduce) {
          break;
        }
      }
    }

    if (!have_cancel) {
      const trading::Side side =
          side_dist(rng) == 0 ? trading::Side::kBuy : trading::Side::kSell;
      const bool aggressive = action >= 80;
      trading::Price price = mid_price;
      if (aggressive) {
        const trading::Price off = aggressive_offset(rng);
        price = side == trading::Side::kBuy ? mid_price + off : mid_price - off;
      } else {
        const trading::Price off = passive_offset(rng);
        price = side == trading::Side::kBuy ? mid_price - off : mid_price + off;
      }
      const trading::OrderId order_id = next_order_id++;
      cmd = MakeNewOrder(order_id, side, price, qty_dist(rng),
                         static_cast<std::uint64_t>(step + 1));
      cancel_candidates.push_back(order_id);
      ++bundle.new_order_cmds;
    }

    const bool ok = ref_book->Process(cmd, ref_sink);
    if (!ok) {
      std::cerr << "Workload generation rejected command at step " << step
                << '\n';
      std::exit(1);
    }
    bundle.commands.push_back(cmd);
  }

  ref_sink.sum.active_orders = ref_book->ActiveOrderCount();
  ref_sink.sum.best_bid = ref_book->BestBid().value_or(0);
  ref_sink.sum.best_ask = ref_book->BestAsk().value_or(0);
  ref_sink.sum.hash = MixHash(ref_sink.sum.hash, ref_sink.sum.active_orders);
  ref_sink.sum.hash = MixHash(ref_sink.sum.hash, ref_sink.sum.trades);
  ref_sink.sum.hash = MixHash(ref_sink.sum.hash, ref_sink.sum.cancels);

  bundle.expected = ref_sink.sum;
  bundle.bid_levels_end = ref_book->ExportL2Snapshot(trading::Side::kBuy).size();
  bundle.ask_levels_end =
      ref_book->ExportL2Snapshot(trading::Side::kSell).size();
  return bundle;
}

template <typename Fn>
void ExecuteForAllocator(AllocatorId id, Fn&& fn) {
  switch (id) {
    case AllocatorId::kFixedPool: {
      auto book = std::make_unique<FixedPoolBook>(1, 1, nullptr);
      fn(*book);
      return;
    }
    case AllocatorId::kPmrUnsyncPool: {
      std::pmr::unsynchronized_pool_resource level_resource;
      auto book = std::make_unique<PmrPoolBook>(1, 1, &level_resource);
      fn(*book);
      return;
    }
    case AllocatorId::kTcMallocLite: {
      te::mem::TcMallocResource level_resource;
      auto book = std::make_unique<TcMallocBook>(1, 1, &level_resource);
      fn(*book);
      return;
    }
    case AllocatorId::kGlibcMalloc: {
      auto book = std::make_unique<MallocBook>(
          1, 1, std::pmr::new_delete_resource());
      fn(*book);
      return;
    }
  }
}

[[nodiscard]] std::uint64_t Percentile(
    const std::vector<std::uint64_t>& sorted_ns, std::size_t numerator,
    std::size_t denominator) noexcept {
  if (sorted_ns.empty()) {
    return 0;
  }
  const std::size_t rank =
      (sorted_ns.size() * numerator + denominator - 1) / denominator;
  return sorted_ns[rank == 0 ? 0 : rank - 1];
}

template <typename T>
[[nodiscard]] T Median(std::vector<T> values) {
  std::sort(values.begin(), values.end());
  return values[values.size() / 2];
}

struct RoundMetrics {
  double throughput_ops_s{0.0};
  std::uint64_t p50_ns{0};
  std::uint64_t p99_ns{0};
  std::uint64_t p999_ns{0};
  bool checksum_ok{true};
};

struct AggregatedMetrics {
  AllocatorId id{};
  std::size_t threads{0};
  double median_ops_s{0.0};
  double min_ops_s{0.0};
  double max_ops_s{0.0};
  std::uint64_t median_p50_ns{0};
  std::uint64_t median_p99_ns{0};
  std::uint64_t median_p999_ns{0};
  bool all_checksums_ok{true};
};

[[nodiscard]] RoundMetrics RunSingleRound(
    AllocatorId id, std::size_t thread_count,
    std::span<const trading::OrderCommand> warmup,
    const WorkloadBundle& workload) {
  std::atomic<bool> all_ok{true};
  std::atomic<std::uint64_t> max_elapsed_ns{0};
  std::vector<std::vector<std::uint64_t>> thread_latencies(thread_count);
  for (auto& lat : thread_latencies) {
    lat.resize(workload.commands.size());
  }

  std::barrier start_throughput(static_cast<std::ptrdiff_t>(thread_count));
  std::barrier end_throughput(static_cast<std::ptrdiff_t>(thread_count));
  std::barrier start_latency(static_cast<std::ptrdiff_t>(thread_count));

  std::vector<std::thread> workers;
  workers.reserve(thread_count);
  for (std::size_t tid = 0; tid < thread_count; ++tid) {
    workers.emplace_back([&, tid]() {
      // 预热：预热线程本地分配器缓存与 CPU 分支预测。
      ExecuteForAllocator(id, [&](auto& warmup_book) {
        NullSink sink;
        for (const auto& cmd : warmup) {
          static_cast<void>(warmup_book.Process(cmd, sink));
        }
      });

      // 阶段 1：纯吞吐（无逐笔 Clock::now() 开销）。
      ExecuteForAllocator(id, [&](auto& book) {
        NullSink sink;
        start_throughput.arrive_and_wait();
        const auto t0 = Clock::now();
        bool ok = true;
        for (const auto& cmd : workload.commands) {
          ok = book.Process(cmd, sink) && ok;
        }
        const auto t1 = Clock::now();
        const auto ns = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0)
                .count());
        std::uint64_t prev = max_elapsed_ns.load(std::memory_order_relaxed);
        while (ns > prev &&
               !max_elapsed_ns.compare_exchange_weak(
                   prev, ns, std::memory_order_relaxed)) {
        }
        if (!ok) {
          all_ok.store(false, std::memory_order_relaxed);
        }
        end_throughput.arrive_and_wait();
      });

      // 阶段 2：逐笔延迟采样 + 确定性结果校验和。
      ExecuteForAllocator(id, [&](auto& book) {
        ChecksumSink sink;
        auto& lat = thread_latencies[tid];
        start_latency.arrive_and_wait();
        bool ok = true;
        for (std::size_t i = 0; i < workload.commands.size(); ++i) {
          const auto t0 = Clock::now();
          ok = book.Process(workload.commands[i], sink) && ok;
          const auto t1 = Clock::now();
          lat[i] = static_cast<std::uint64_t>(
              std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0)
                  .count());
        }
        sink.sum.active_orders = book.ActiveOrderCount();
        sink.sum.best_bid = book.BestBid().value_or(0);
        sink.sum.best_ask = book.BestAsk().value_or(0);
        sink.sum.hash = MixHash(sink.sum.hash, sink.sum.active_orders);
        sink.sum.hash = MixHash(sink.sum.hash, sink.sum.trades);
        sink.sum.hash = MixHash(sink.sum.hash, sink.sum.cancels);
        if (!ok || !(sink.sum == workload.expected)) {
          all_ok.store(false, std::memory_order_relaxed);
        }
      });
    });
  }

  for (auto& w : workers) {
    w.join();
  }

  const std::uint64_t elapsed_ns =
      std::max<std::uint64_t>(1, max_elapsed_ns.load(std::memory_order_relaxed));
  const double total_orders =
      static_cast<double>(workload.commands.size()) *
      static_cast<double>(thread_count);
  const double throughput_ops_s =
      total_orders * 1'000'000'000.0 / static_cast<double>(elapsed_ns);

  std::vector<std::uint64_t> all_latencies;
  all_latencies.reserve(workload.commands.size() * thread_count);
  for (const auto& lat : thread_latencies) {
    all_latencies.insert(all_latencies.end(), lat.begin(), lat.end());
  }
  std::sort(all_latencies.begin(), all_latencies.end());

  return {
      .throughput_ops_s = throughput_ops_s,
      .p50_ns = Percentile(all_latencies, 50, 100),
      .p99_ns = Percentile(all_latencies, 99, 100),
      .p999_ns = Percentile(all_latencies, 999, 1000),
      .checksum_ok = all_ok.load(std::memory_order_relaxed),
  };
}

[[nodiscard]] double CalibrateSteadyClockNs() noexcept {
  constexpr int kSamples = 100'000;
  const auto t0 = Clock::now();
  volatile std::int64_t sink = 0;
  for (int i = 0; i < kSamples; ++i) {
    sink = Clock::now().time_since_epoch().count();
  }
  const auto t1 = Clock::now();
  static_cast<void>(sink);
  return static_cast<double>(
             std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0)
                 .count()) /
         static_cast<double>(kSamples);
}

[[nodiscard]] bool ParsePositiveSize(std::string_view text,
                                     std::size_t& out) noexcept {
  std::size_t value = 0;
  const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(),
                                         value);
  if (ec != std::errc{} || end != text.data() + text.size() || value == 0) {
    return false;
  }
  out = value;
  return true;
}

[[nodiscard]] std::int64_t PeakRssKiB() noexcept {
  struct rusage usage{};
  if (getrusage(RUSAGE_SELF, &usage) != 0) {
    return -1;
  }
  return static_cast<std::int64_t>(usage.ru_maxrss);
}

void PrintTableHeader(std::size_t threads) {
  std::cout << "\n=== Shards: " << threads
            << (threads == 1 ? " thread" : " threads")
            << " (1 independent OrderBook per thread) ===\n";
  std::cout << std::left << std::setw(26) << "Allocator" << std::right
            << std::setw(14) << "med orders/s" << std::setw(14) << "min orders/s"
            << std::setw(14) << "max orders/s" << std::setw(10) << "P50 ns"
            << std::setw(10) << "P99 ns" << std::setw(11) << "P99.9 ns"
            << std::setw(10) << "checksum" << '\n';
}

void PrintAggregatedRow(const AggregatedMetrics& m) {
  std::cout << std::left << std::setw(26) << AllocatorName(m.id) << std::right
            << std::setw(14) << std::fixed << std::setprecision(0)
            << m.median_ops_s << std::setw(14) << m.min_ops_s << std::setw(14)
            << m.max_ops_s << std::setw(10) << m.median_p50_ns << std::setw(10)
            << m.median_p99_ns << std::setw(11) << m.median_p999_ns
            << std::setw(10) << (m.all_checksums_ok ? "OK" : "FAIL") << '\n';
}

}  // namespace

int main(int argc, char** argv) {
  std::size_t commands_per_shard = kDefaultCommands;
  std::size_t rounds = kDefaultRounds;
  std::vector<std::size_t> thread_counts(kDefaultThreadCounts.begin(),
                                         kDefaultThreadCounts.end());
  std::string_view only_config;

  for (int i = 1; i < argc; ++i) {
    const std::string_view arg{argv[i]};
    if (arg == "--commands" && i + 1 < argc) {
      if (!ParsePositiveSize(argv[++i], commands_per_shard)) {
        std::cerr << "Invalid --commands value\n";
        return 2;
      }
    } else if (arg == "--rounds" && i + 1 < argc) {
      if (!ParsePositiveSize(argv[++i], rounds)) {
        std::cerr << "Invalid --rounds value\n";
        return 2;
      }
    } else if (arg == "--threads" && i + 1 < argc) {
      std::size_t t = 0;
      if (!ParsePositiveSize(argv[++i], t)) {
        std::cerr << "Invalid --threads value\n";
        return 2;
      }
      thread_counts = {t};
    } else if (arg == "--config" && i + 1 < argc) {
      only_config = argv[++i];
    } else if (arg == "--help" || arg == "-h") {
      std::cout << "Usage: allocator_four_way_bench [--commands N] [--rounds R] "
                   "[--threads T] [--config fixed_pool|pmr_pool|tcmalloc_lite|"
                   "glibc_malloc]\n";
      return 0;
    } else {
      std::cerr << "Unknown or incomplete argument: " << arg << '\n';
      return 2;
    }
  }

  std::vector<AllocatorId> configs;
  constexpr std::array<AllocatorId, kAllocatorCount> kAllConfigs{
      AllocatorId::kFixedPool,
      AllocatorId::kPmrUnsyncPool,
      AllocatorId::kTcMallocLite,
      AllocatorId::kGlibcMalloc,
  };
  for (AllocatorId id : kAllConfigs) {
    if (only_config.empty() || AllocatorShortKey(id) == only_config) {
      configs.push_back(id);
    }
  }
  if (configs.empty()) {
    std::cerr << "Unknown --config value: " << only_config << '\n';
    return 2;
  }

  const std::size_t warmup_count =
      std::min(kWarmupCommands, commands_per_shard);
  const auto workload =
      GenerateWorkload(commands_per_shard, 0x20261225ULL);
  const std::span<const trading::OrderCommand> warmup_span(
      workload.commands.data(), warmup_count);
  const double clock_overhead_ns = CalibrateSteadyClockNs();

  std::cout << "MatchEngine 4-Way Allocator Benchmark (kSparseOrdered)\n";
  std::cout << "commands_per_shard=" << commands_per_shard
            << " warmup=" << warmup_count
            << " rounds=" << rounds
            << " order_capacity=" << kOrderCapacity
            << " sizeof(OrderNode)=" << sizeof(matchcore::OrderNode)
            << " sizeof(FixedPoolBook)=" << sizeof(FixedPoolBook)
            << " sizeof(TcMallocBook)=" << sizeof(TcMallocBook)
            << " steady_clock_now_ns=" << std::fixed << std::setprecision(1)
            << clock_overhead_ns << '\n';
  std::cout << "workload: new_orders=" << workload.new_order_cmds
            << " cancel_cmds=" << workload.cancel_cmds
            << " end_bid_levels=" << workload.bid_levels_end
            << " end_ask_levels=" << workload.ask_levels_end << '\n';
  std::cout << "expected_checksum: acks=" << workload.expected.acks
            << " trades=" << workload.expected.trades
            << " cancels=" << workload.expected.cancels
            << " rejects=" << workload.expected.rejects
            << " deltas=" << workload.expected.deltas
            << " exec_qty=" << workload.expected.exec_qty
            << " active=" << workload.expected.active_orders
            << " best_bid=" << workload.expected.best_bid
            << " best_ask=" << workload.expected.best_ask
            << " hash=0x" << std::hex << workload.expected.hash << std::dec
            << '\n';

  bool overall_ok = true;
  for (std::size_t threads : thread_counts) {
    std::vector<std::vector<RoundMetrics>> per_config_rounds(configs.size());
    for (auto& v : per_config_rounds) {
      v.reserve(rounds);
    }

    // 每轮轮转执行顺序，减弱睿频/热节流与缓存状态偏差。
    for (std::size_t r = 0; r < rounds; ++r) {
      for (std::size_t offset = 0; offset < configs.size(); ++offset) {
        const std::size_t idx = (r + offset) % configs.size();
        const RoundMetrics rm =
            RunSingleRound(configs[idx], threads, warmup_span, workload);
        if (!rm.checksum_ok) {
          overall_ok = false;
        }
        per_config_rounds[idx].push_back(rm);
      }
    }

    PrintTableHeader(threads);
    for (std::size_t i = 0; i < configs.size(); ++i) {
      std::vector<double> ops;
      std::vector<std::uint64_t> p50s;
      std::vector<std::uint64_t> p99s;
      std::vector<std::uint64_t> p999s;
      bool ok = true;
      for (const auto& rm : per_config_rounds[i]) {
        ops.push_back(rm.throughput_ops_s);
        p50s.push_back(rm.p50_ns);
        p99s.push_back(rm.p99_ns);
        p999s.push_back(rm.p999_ns);
        ok = ok && rm.checksum_ok;
      }
      const auto [min_it, max_it] =
          std::minmax_element(ops.begin(), ops.end());
      AggregatedMetrics agg{
          .id = configs[i],
          .threads = threads,
          .median_ops_s = Median(ops),
          .min_ops_s = *min_it,
          .max_ops_s = *max_it,
          .median_p50_ns = Median(p50s),
          .median_p99_ns = Median(p99s),
          .median_p999_ns = Median(p999s),
          .all_checksums_ok = ok,
      };
      PrintAggregatedRow(agg);
    }
  }

  std::cout << "\npeak_rss_kib=" << PeakRssKiB();
  if (only_config.empty() || only_config == "tcmalloc_lite") {
    const auto stats = te::mem::GetStats();
    std::cout << " te_mem_os_allocated_bytes=" << stats.os_allocated_bytes
              << " te_mem_os_freed_bytes=" << stats.os_freed_bytes
              << " te_mem_active_spans=" << stats.active_spans
              << " te_mem_free_pages=" << stats.free_pages;
  }
  std::cout << '\n';

  if (!overall_ok) {
    std::cerr << "ERROR: checksum or command validation mismatch!\n";
    return 1;
  }
  return 0;
}
