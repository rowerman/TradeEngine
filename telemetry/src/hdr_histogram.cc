#include "telemetry/hdr_histogram.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <limits>
#include <ostream>
#include <string_view>

namespace telemetry {
namespace {

constexpr std::uint64_t kMaxValue = std::numeric_limits<std::uint64_t>::max();
constexpr std::array<double, 5> kReportPercentiles{
    50.0, 90.0, 99.0, 99.9, 99.99};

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
  const unsigned int octave = std::bit_width(value) - 1U;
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

void LatencyHistogramSet::Record(
    const trading::TraceAndOrderMeta& meta) noexcept {
  if (meta.ts_ingress_ns != 0 && meta.ts_risk_ns >= meta.ts_ingress_ns &&
      meta.ts_risk_ns != 0) {
    Record(
        LatencyMetric::kRisk,
        meta.ts_risk_ns - meta.ts_ingress_ns);
  }
  if (meta.ts_risk_ns != 0 && meta.ts_match_ns >= meta.ts_risk_ns &&
      meta.ts_match_ns != 0) {
    Record(
        LatencyMetric::kMatch,
        meta.ts_match_ns - meta.ts_risk_ns);
  }
  if (meta.ts_ingress_ns != 0 && meta.ts_egress_ns >= meta.ts_ingress_ns &&
      meta.ts_egress_ns != 0) {
    Record(
        LatencyMetric::kEndToEnd,
        meta.ts_egress_ns - meta.ts_ingress_ns);
  }
}

void LatencyHistogramSet::Record(
    LatencyMetric metric,
    std::uint64_t latency_ns) noexcept {
  if (metric < LatencyMetric::kRisk ||
      metric > LatencyMetric::kEndToEnd) {
    return;
  }
  histograms_[static_cast<std::size_t>(metric)].RecordValue(latency_ns);
}

void LatencyHistogramSet::Merge(
    const LatencyHistogramSet& other) noexcept {
  for (std::size_t i = 0; i < histograms_.size(); ++i) {
    histograms_[i].Merge(other.histograms_[i]);
  }
}

void LatencyHistogramSet::Reset() noexcept {
  for (auto& histogram : histograms_) {
    histogram.Reset();
  }
}

std::uint64_t LatencyHistogramSet::Count(
    LatencyMetric metric) const noexcept {
  if (metric < LatencyMetric::kRisk ||
      metric > LatencyMetric::kEndToEnd) {
    return 0;
  }
  return histograms_[static_cast<std::size_t>(metric)].Count();
}

void LatencyHistogramSet::DumpReport(std::ostream& os) const {
  WriteMarkdownHeader(os);
  WriteMarkdownRow(os, "T_risk", histograms_[0]);
  WriteMarkdownRow(os, "T_match", histograms_[1]);
  WriteMarkdownRow(os, "T_e2e", histograms_[2]);
}

void LatencyHistogramSet::DumpCsv(std::ostream& os) const {
  WriteCsvHeader(os);
  WriteCsvRow(os, "T_risk", histograms_[0]);
  WriteCsvRow(os, "T_match", histograms_[1]);
  WriteCsvRow(os, "T_e2e", histograms_[2]);
}

}  // namespace telemetry
