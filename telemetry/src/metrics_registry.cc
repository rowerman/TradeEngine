#include "telemetry/metrics_registry.h"

#include <array>
#include <charconv>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>

#include "telemetry/clock.h"

namespace telemetry {
namespace {

static_assert(
    std::atomic<std::uint64_t>::is_always_lock_free,
    "指标原子槽位必须始终无锁");

constexpr std::size_t kLatencySliceCount = 10;
constexpr std::uint64_t kLatencySliceNs = 1'000'000'000ULL;
constexpr std::size_t kExactLatencyBuckets = 256;
constexpr std::size_t kLatencySubBuckets = 32;
constexpr std::size_t kHighLatencyOctaves = 56;
constexpr std::size_t kLatencyBucketCount =
    kExactLatencyBuckets + kHighLatencyOctaves * kLatencySubBuckets;
constexpr std::uint64_t kCountMask = 0xffffffffULL;

constexpr std::array<std::string_view, kMetricsModuleCount>
    kModuleNames{
        "oms",
        "riskgate",
        "matchcore",
        "feedhub",
        "raftkv",
        "raftpd",
        "raftproxy",
    };

constexpr std::array<std::string_view, kMetricsLatencyCount>
    kLatencyNames{
        "risk",
        "match",
        "e2e",
        "raft_commit",
        "raft_apply",
        "storage_txn",
    };

std::uint64_t AddSaturating(
    std::uint64_t left,
    std::uint64_t right) noexcept {
  constexpr auto maximum = std::numeric_limits<std::uint64_t>::max();
  return right > maximum - left ? maximum : left + right;
}

unsigned int BitWidth(std::uint64_t value) noexcept {
  if (value == 0) {
    return 0U;
  }
#if defined(__GNUC__) || defined(__clang__)
  constexpr unsigned int kUllBits =
      static_cast<unsigned int>(sizeof(unsigned long long) * CHAR_BIT);
  return kUllBits -
         static_cast<unsigned int>(
             __builtin_clzll(static_cast<unsigned long long>(value)));
#else
  unsigned int width = 0U;
  while (value != 0) {
    value >>= 1U;
    ++width;
  }
  return width;
#endif
}

std::size_t LatencyBucketIndex(std::uint64_t ns) noexcept {
  if (ns < kExactLatencyBuckets) {
    return static_cast<std::size_t>(ns);
  }

  const unsigned int octave = BitWidth(ns) - 1U;
  const unsigned int shift = octave - 5U;
  const std::size_t normalized =
      static_cast<std::size_t>(ns >> shift);
  return kExactLatencyBuckets +
         static_cast<std::size_t>(octave - 8U) *
             kLatencySubBuckets +
         normalized - kLatencySubBuckets;
}

std::uint64_t LatencyBucketRepresentative(
    std::size_t bucket) noexcept {
  if (bucket < kExactLatencyBuckets) {
    return static_cast<std::uint64_t>(bucket);
  }

  const std::size_t high_bucket =
      bucket - kExactLatencyBuckets;
  const unsigned int octave =
      8U + static_cast<unsigned int>(
               high_bucket / kLatencySubBuckets);
  const unsigned int shift = octave - 5U;
  const std::size_t normalized =
      kLatencySubBuckets +
      high_bucket % kLatencySubBuckets;
  const std::uint64_t lower =
      static_cast<std::uint64_t>(normalized) << shift;
  const std::uint64_t width = std::uint64_t{1} << shift;
  return lower + width / 2U;
}

std::string FormatRatio(std::uint64_t rejected,
                        std::uint64_t total) {
  if (total == 0) {
    return "0";
  }

  const double ratio =
      static_cast<double>(rejected) / static_cast<double>(total);
  std::array<char, 32> buffer{};
  const auto result = std::to_chars(
      buffer.data(), buffer.data() + buffer.size(), ratio,
      std::chars_format::fixed, 9);
  if (result.ec != std::errc{}) {
    return "0";
  }
  return std::string(buffer.data(), result.ptr);
}

void AppendCounter(
    std::string& output,
    std::string_view name,
    std::string_view module,
    std::uint64_t value) {
  output.append(name);
  output.append("{module=\"");
  output.append(module);
  output.append("\"} ");
  output.append(std::to_string(value));
  output.push_back('\n');
}

}  // namespace

struct MetricsRegistry::LatencyWindow {
  struct alignas(64) Slice {
    std::array<std::atomic<std::uint64_t>, kLatencyBucketCount> buckets{};
  };

  LatencyWindow() {
    for (Slice& slice : slices) {
      for (auto& bucket : slice.buckets) {
        bucket.store(0, std::memory_order_relaxed);
      }
    }
  }

  std::array<Slice, kLatencySliceCount> slices;
};

MetricsRegistry::MetricsRegistry() {
  for (auto& window : latency_windows_) {
    window = std::make_unique<LatencyWindow>();
  }
}

MetricsRegistry::~MetricsRegistry() = default;

std::size_t MetricsRegistry::ModuleIndex(
    MetricsModule module) noexcept {
  const auto index = static_cast<std::size_t>(module);
  return index < kMetricsModuleCount
             ? index
             : std::numeric_limits<std::size_t>::max();
}

std::size_t MetricsRegistry::LatencyIndex(
    MetricsLatency metric) noexcept {
  const auto index = static_cast<std::size_t>(metric);
  return index < kMetricsLatencyCount
             ? index
             : std::numeric_limits<std::size_t>::max();
}

void MetricsRegistry::RecordEvent(
    MetricsModule module,
    std::uint64_t count) noexcept {
  const std::size_t index = ModuleIndex(module);
  if (index != std::numeric_limits<std::size_t>::max()) {
    events_[index].value.fetch_add(
        count, std::memory_order_relaxed);
  }
}

void MetricsRegistry::SetQueueDepth(
    MetricsModule module,
    std::uint64_t depth) noexcept {
  const std::size_t index = ModuleIndex(module);
  if (index != std::numeric_limits<std::size_t>::max()) {
    queue_depths_[index].value.store(
        depth, std::memory_order_relaxed);
  }
}

void MetricsRegistry::RecordBackpressure(
    MetricsModule module,
    std::uint64_t count) noexcept {
  const std::size_t index = ModuleIndex(module);
  if (index != std::numeric_limits<std::size_t>::max()) {
    backpressure_[index].value.fetch_add(
        count, std::memory_order_relaxed);
  }
}

void MetricsRegistry::RecordRiskDecision(bool accepted) noexcept {
  risk_decisions_.value.fetch_add(
      1, std::memory_order_relaxed);
  if (!accepted) {
    risk_rejections_.value.fetch_add(
        1, std::memory_order_relaxed);
  }
}

void MetricsRegistry::RecordLatency(
    MetricsLatency metric,
    std::uint64_t latency_ns) noexcept {
  RecordLatencyAt(metric, latency_ns, NowNs());
}

void MetricsRegistry::RecordLatencyAt(
    MetricsLatency metric,
    std::uint64_t latency_ns,
    std::uint64_t timestamp_ns) noexcept {
  const std::size_t metric_index = LatencyIndex(metric);
  if (metric_index == std::numeric_limits<std::size_t>::max()) {
    return;
  }

  const std::uint64_t epoch = timestamp_ns / kLatencySliceNs;
  const std::uint64_t epoch_bits =
      (epoch & kCountMask) << 32U;
  const std::size_t slice_index =
      static_cast<std::size_t>(epoch % kLatencySliceCount);
  const std::size_t bucket_index =
      LatencyBucketIndex(latency_ns);
  auto& cell =
      latency_windows_[metric_index]
          ->slices[slice_index]
          .buckets[bucket_index];

  std::uint64_t current =
      cell.load(std::memory_order_relaxed);
  while (true) {
    // 高 32 位存时间片代数，低 32 位存样本数；换代时整体 CAS 清零。
    const std::uint64_t current_epoch = current >> 32U;
    const std::uint64_t current_count = current & kCountMask;
    if (current_epoch != (epoch & kCountMask)) {
      constexpr std::uint64_t kFirstSample = 1;
      if (cell.compare_exchange_weak(
              current, epoch_bits | kFirstSample,
              std::memory_order_relaxed,
              std::memory_order_relaxed)) {
        return;
      }
      continue;
    }
    if (current_count == kCountMask) {
      return;
    }

    const std::uint64_t next = current + 1U;
    if (cell.compare_exchange_weak(
            current, next, std::memory_order_relaxed,
            std::memory_order_relaxed)) {
      return;
    }
  }
}

std::uint64_t MetricsRegistry::LatencyP99At(
    MetricsLatency metric,
    std::uint64_t timestamp_ns) const noexcept {
  const std::size_t metric_index = LatencyIndex(metric);
  if (metric_index == std::numeric_limits<std::size_t>::max()) {
    return 0;
  }

  const LatencyWindow& window =
      *latency_windows_[metric_index];
  const std::uint64_t current_epoch =
      timestamp_ns / kLatencySliceNs;
  std::array<std::uint64_t, kLatencyBucketCount> counts{};
  std::uint64_t total = 0;

  for (std::size_t bucket = 0;
       bucket < kLatencyBucketCount; ++bucket) {
    std::uint64_t bucket_count = 0;
    for (std::size_t offset = 0;
         offset < kLatencySliceCount; ++offset) {
      if (current_epoch < offset) {
        break;
      }
      const std::uint64_t expected_epoch =
          current_epoch - offset;
      const std::size_t slice_index =
          static_cast<std::size_t>(
              expected_epoch % kLatencySliceCount);
      const std::uint64_t packed =
          window.slices[slice_index]
              .buckets[bucket]
              .load(std::memory_order_relaxed);
      if ((packed >> 32U) == (expected_epoch & kCountMask)) {
        bucket_count = AddSaturating(
            bucket_count, packed & kCountMask);
      }
    }
    counts[bucket] = bucket_count;
    total = AddSaturating(total, bucket_count);
  }

  if (total == 0) {
    return 0;
  }

  // 最近秩 P99：ceil(total * 0.99) = total - floor(total / 100)。
  const std::uint64_t target_rank =
      total - total / 100U;
  std::uint64_t cumulative = 0;
  for (std::size_t bucket = 0;
       bucket < kLatencyBucketCount; ++bucket) {
    cumulative = AddSaturating(
        cumulative, counts[bucket]);
    if (cumulative >= target_rank) {
      return LatencyBucketRepresentative(bucket);
    }
  }
  return 0;
}

std::uint64_t MetricsRegistry::LatencyP99(
    MetricsLatency metric) const noexcept {
  return LatencyP99At(metric, NowNs());
}

std::uint64_t MetricsRegistry::LatencySampleCountAt(
    MetricsLatency metric,
    std::uint64_t timestamp_ns) const noexcept {
  const std::size_t metric_index = LatencyIndex(metric);
  if (metric_index == std::numeric_limits<std::size_t>::max()) {
    return 0;
  }

  const LatencyWindow& window =
      *latency_windows_[metric_index];
  const std::uint64_t current_epoch =
      timestamp_ns / kLatencySliceNs;
  std::uint64_t total = 0;
  for (std::size_t offset = 0;
       offset < kLatencySliceCount; ++offset) {
    if (current_epoch < offset) {
      break;
    }
    const std::uint64_t expected_epoch =
        current_epoch - offset;
    const std::size_t slice_index =
        static_cast<std::size_t>(
            expected_epoch % kLatencySliceCount);
    for (const auto& bucket :
         window.slices[slice_index].buckets) {
      const std::uint64_t packed =
          bucket.load(std::memory_order_relaxed);
      if ((packed >> 32U) ==
          (expected_epoch & kCountMask)) {
        total = AddSaturating(
            total, packed & kCountMask);
      }
    }
  }
  return total;
}

std::uint64_t MetricsRegistry::LatencySampleCount(
    MetricsLatency metric) const noexcept {
  return LatencySampleCountAt(metric, NowNs());
}

std::string MetricsRegistry::ExportPrometheus() const {
  std::string output;
  output.reserve(4096);
  output.append(
      "# HELP tradeengine_module_events_total "
      "Completed module events.\n"
      "# TYPE tradeengine_module_events_total counter\n");
  for (std::size_t index = 0;
       index < kMetricsModuleCount; ++index) {
    AppendCounter(
        output, "tradeengine_module_events_total",
        kModuleNames[index],
        events_[index].value.load(
            std::memory_order_relaxed));
  }

  output.append(
      "# HELP tradeengine_queue_depth "
      "Current module queue depth.\n"
      "# TYPE tradeengine_queue_depth gauge\n");
  for (std::size_t index = 0;
       index < kMetricsModuleCount; ++index) {
    AppendCounter(
        output, "tradeengine_queue_depth",
        kModuleNames[index],
        queue_depths_[index].value.load(
            std::memory_order_relaxed));
  }

  output.append(
      "# HELP tradeengine_queue_backpressure_total "
      "Queue-full backpressure events.\n"
      "# TYPE tradeengine_queue_backpressure_total counter\n");
  for (std::size_t index = 0;
       index < kMetricsModuleCount; ++index) {
    AppendCounter(
        output, "tradeengine_queue_backpressure_total",
        kModuleNames[index],
        backpressure_[index].value.load(
            std::memory_order_relaxed));
  }

  const std::uint64_t decisions =
      risk_decisions_.value.load(
          std::memory_order_relaxed);
  const std::uint64_t rejections =
      risk_rejections_.value.load(
          std::memory_order_relaxed);
  output.append(
      "# HELP tradeengine_risk_decisions_total "
      "Completed risk decisions.\n"
      "# TYPE tradeengine_risk_decisions_total counter\n"
      "tradeengine_risk_decisions_total ");
  output.append(std::to_string(decisions));
  output.append(
      "\n# HELP tradeengine_risk_rejections_total "
      "Rejected risk decisions.\n"
      "# TYPE tradeengine_risk_rejections_total counter\n"
      "tradeengine_risk_rejections_total ");
  output.append(std::to_string(rejections));
  output.append(
      "\n# HELP tradeengine_risk_rejection_ratio "
      "Rejected risk decisions divided by all decisions.\n"
      "# TYPE tradeengine_risk_rejection_ratio gauge\n"
      "tradeengine_risk_rejection_ratio ");
  output.append(FormatRatio(rejections, decisions));
  output.push_back('\n');

  output.append(
      "# HELP tradeengine_latency_p99_nanoseconds "
      "P99 latency over the current 10-second window.\n"
      "# TYPE tradeengine_latency_p99_nanoseconds gauge\n");
  const std::uint64_t now = NowNs();
  for (std::size_t index = 0;
       index < kMetricsLatencyCount; ++index) {
    output.append(
        "tradeengine_latency_p99_nanoseconds{stage=\"");
    output.append(kLatencyNames[index]);
    output.append("\"} ");
    output.append(std::to_string(
        LatencyP99At(
            static_cast<MetricsLatency>(index), now)));
    output.push_back('\n');
  }

  output.append(
      "# HELP tradeengine_latency_window_samples "
      "Samples in the current latency sliding window.\n"
      "# TYPE tradeengine_latency_window_samples gauge\n");
  for (std::size_t index = 0;
       index < kMetricsLatencyCount; ++index) {
    output.append(
        "tradeengine_latency_window_samples{stage=\"");
    output.append(kLatencyNames[index]);
    output.append("\"} ");
    output.append(std::to_string(
        LatencySampleCountAt(
            static_cast<MetricsLatency>(index), now)));
    output.push_back('\n');
  }
  return output;
}

}  // namespace telemetry
