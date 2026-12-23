#include "telemetry/latency_histogram_set.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <ostream>
#include <string_view>

namespace telemetry {
namespace {

constexpr std::array<double, 5> kReportPercentiles{
    50.0, 90.0, 99.0, 99.9, 99.99};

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
