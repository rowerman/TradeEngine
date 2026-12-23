#include "telemetry/hdr_histogram.h"

#include <algorithm>
#include <array>
#include <climits>
#include <cmath>
#include <limits>
#include <ostream>
#include <string_view>

namespace telemetry {
namespace {

constexpr std::uint64_t kMaxValue = std::numeric_limits<std::uint64_t>::max();
constexpr std::array<double, 5> kReportPercentiles{
    50.0, 90.0, 99.0, 99.9, 99.99};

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

std::uint64_t AddSaturating(
    std::uint64_t left,
    std::uint64_t right) noexcept {
  return right > kMaxValue - left ? kMaxValue : left + right;
}

void WriteMarkdownHeader(std::ostream& os) {
  os << "| Metric | Count | P50 (ns) | P90 (ns) | P99 (ns) | P99.9 (ns) "
        "| P99.99 (ns) | Max (ns) |\n"
     << "| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |\n";
}

void WriteMarkdownRow(
    std::ostream& os,
    std::string_view label,
    const HdrHistogram& histogram) {
  os << "| " << label << " | " << histogram.Count();
  for (const double percentile : kReportPercentiles) {
    os << " | " << histogram.ValueAtPercentile(percentile);
  }
  os << " | " << histogram.Max() << " |\n";
}

void WriteCsvHeader(std::ostream& os) {
  os << "metric,count,p50_ns,p90_ns,p99_ns,p99_9_ns,p99_99_ns,max_ns\n";
}

void WriteCsvRow(
    std::ostream& os,
    std::string_view label,
    const HdrHistogram& histogram) {
  os << label << ',' << histogram.Count();
  for (const double percentile : kReportPercentiles) {
    os << ',' << histogram.ValueAtPercentile(percentile);
  }
  os << ',' << histogram.Max() << '\n';
}

}  // namespace

HdrHistogram::HdrHistogram()
    : buckets_(kBucketCount, 0),
      min_(kMaxValue) {}

std::size_t HdrHistogram::BucketIndex(std::uint64_t value) noexcept {
  if (value < kExactBucketCount) {
    return static_cast<std::size_t>(value);
  }

  // 每个倍频切成 128 个线性子桶，保留最高 8 位有效信息。
  const unsigned int octave = BitWidth(value) - 1U;
  const unsigned int shift = octave - 7U;
  const std::size_t normalized =
      static_cast<std::size_t>(value >> shift);
  return kExactBucketCount +
         static_cast<std::size_t>(octave - 8U) * kSubBucketCount +
         normalized - kSubBucketCount;
}

std::uint64_t HdrHistogram::BucketRepresentative(
    std::size_t bucket) noexcept {
  if (bucket < kExactBucketCount) {
    return static_cast<std::uint64_t>(bucket);
  }

  const std::size_t high_bucket = bucket - kExactBucketCount;
  const unsigned int octave =
      8U + static_cast<unsigned int>(high_bucket / kSubBucketCount);
  const unsigned int shift = octave - 7U;
  const std::size_t normalized =
      kSubBucketCount + high_bucket % kSubBucketCount;
  const std::uint64_t lower =
      static_cast<std::uint64_t>(normalized) << shift;
  const std::uint64_t width = std::uint64_t{1} << shift;
  return lower + (width - 1U) / 2U;
}

void HdrHistogram::RecordValue(std::uint64_t ns) noexcept {
  ++buckets_[BucketIndex(ns)];
  ++total_count_;
  min_ = std::min(min_, ns);
  max_ = std::max(max_, ns);
}

std::uint64_t HdrHistogram::ValueAtPercentile(
    double percentile) const noexcept {
  if (total_count_ == 0 || !std::isfinite(percentile) ||
      percentile < 0.0 || percentile > 100.0) {
    return 0;
  }
  if (percentile <= 0.0) {
    return min_;
  }
  if (percentile >= 100.0) {
    return max_;
  }

  const long double scaled_rank =
      static_cast<long double>(total_count_) *
      static_cast<long double>(percentile) / 100.0L;
  const auto rounded_rank = static_cast<std::uint64_t>(
      std::ceil(scaled_rank));
  const std::uint64_t target_rank =
      std::clamp<std::uint64_t>(rounded_rank, 1, total_count_);

  std::uint64_t cumulative = 0;
  for (std::size_t bucket = 0; bucket < buckets_.size(); ++bucket) {
    cumulative = AddSaturating(cumulative, buckets_[bucket]);
    if (cumulative >= target_rank) {
      return BucketRepresentative(bucket);
    }
  }
  return max_;
}

void HdrHistogram::Merge(const HdrHistogram& other) noexcept {
  if (other.total_count_ == 0) {
    return;
  }

  const bool was_empty = total_count_ == 0;
  for (std::size_t bucket = 0; bucket < buckets_.size(); ++bucket) {
    buckets_[bucket] = AddSaturating(buckets_[bucket], other.buckets_[bucket]);
  }
  total_count_ = AddSaturating(total_count_, other.total_count_);
  min_ = was_empty ? other.min_ : std::min(min_, other.min_);
  max_ = was_empty ? other.max_ : std::max(max_, other.max_);
}

void HdrHistogram::Reset() noexcept {
  std::fill(buckets_.begin(), buckets_.end(), 0);
  total_count_ = 0;
  min_ = kMaxValue;
  max_ = 0;
}

void HdrHistogram::DumpReport(std::ostream& os) const {
  WriteMarkdownHeader(os);
  WriteMarkdownRow(os, "latency", *this);
}

void HdrHistogram::DumpCsv(std::ostream& os) const {
  WriteCsvHeader(os);
  WriteCsvRow(os, "latency", *this);
}

}  // namespace telemetry
