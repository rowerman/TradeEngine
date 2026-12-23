#include "telemetry/hdr_histogram.h"
#include "telemetry/latency_histogram_set.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <sstream>
#include <vector>

namespace {

constexpr std::size_t kSampleCount = 1'000'000;
constexpr std::size_t kSpikeCount = 10'000;
constexpr std::array<double, 5> kAcceptancePercentiles{
    50.0, 90.0, 99.0, 99.9, 99.99};

std::uint64_t ExactPercentile(
    const std::vector<std::uint64_t>& sorted,
    double percentile) {
  const auto scaled =
      static_cast<long double>(sorted.size()) *
      static_cast<long double>(percentile) / 100.0L;
  const std::size_t rank = static_cast<std::size_t>(std::ceil(scaled));
  return sorted[std::clamp<std::size_t>(rank, 1, sorted.size()) - 1];
}

double RelativeError(std::uint64_t actual, std::uint64_t expected) {
  return std::abs(
             static_cast<double>(actual) -
             static_cast<double>(expected)) /
         static_cast<double>(expected);
}

TEST(HdrHistogramTest, EmptyHistogramAndInvalidPercentilesReturnZero) {
  const telemetry::HdrHistogram histogram;

  EXPECT_EQ(histogram.Count(), 0U);
  EXPECT_EQ(histogram.Min(), 0U);
  EXPECT_EQ(histogram.Max(), 0U);
  EXPECT_EQ(histogram.ValueAtPercentile(0.0), 0U);
  EXPECT_EQ(histogram.ValueAtPercentile(50.0), 0U);
  EXPECT_EQ(histogram.ValueAtPercentile(100.0), 0U);
  EXPECT_EQ(histogram.BucketCount(), telemetry::HdrHistogram::kBucketCount);
}

TEST(HdrHistogramTest, KeepsLowValuesExactAndHandlesUint64Maximum) {
  telemetry::HdrHistogram histogram;
  histogram.RecordValue(0);
  histogram.RecordValue(1);
  histogram.RecordValue(127);
  histogram.RecordValue(255);
  histogram.RecordValue(256);
  histogram.RecordValue(std::numeric_limits<std::uint64_t>::max());

  EXPECT_EQ(histogram.Count(), 6U);
  EXPECT_EQ(histogram.Min(), 0U);
  EXPECT_EQ(
      histogram.Max(),
      std::numeric_limits<std::uint64_t>::max());
  EXPECT_EQ(histogram.ValueAtPercentile(0.0), 0U);
  EXPECT_EQ(histogram.ValueAtPercentile(100.0), histogram.Max());
  EXPECT_EQ(histogram.ValueAtPercentile(-1.0), 0U);
  EXPECT_EQ(histogram.ValueAtPercentile(101.0), 0U);
  EXPECT_EQ(
      histogram.ValueAtPercentile(
          std::numeric_limits<double>::quiet_NaN()),
      0U);
}

TEST(HdrHistogramTest, MergesCountsRangesAndSelfMerge) {
  telemetry::HdrHistogram first;
  first.RecordValue(100);
  first.RecordValue(200);

  telemetry::HdrHistogram second;
  second.RecordValue(300);
  second.RecordValue(400);

  first.Merge(second);
  EXPECT_EQ(first.Count(), 4U);
  EXPECT_EQ(first.Min(), 100U);
  EXPECT_EQ(first.Max(), 400U);
  EXPECT_EQ(first.ValueAtPercentile(50.0), 200U);
  EXPECT_EQ(first.ValueAtPercentile(75.0), 300U);

  first.Merge(first);
  EXPECT_EQ(first.Count(), 8U);
  EXPECT_EQ(first.Min(), 100U);
  EXPECT_EQ(first.Max(), 400U);
  EXPECT_EQ(first.ValueAtPercentile(50.0), 200U);

  telemetry::HdrHistogram empty;
  empty.Merge(second);
  EXPECT_EQ(empty.Count(), 2U);
  EXPECT_EQ(empty.Min(), 300U);
  EXPECT_EQ(empty.Max(), 400U);

  first.Reset();
  EXPECT_EQ(first.Count(), 0U);
  EXPECT_EQ(first.Min(), 0U);
  EXPECT_EQ(first.Max(), 0U);
  first.Merge(empty);
  EXPECT_EQ(first.Count(), 2U);
  first.Merge(telemetry::HdrHistogram{});
  EXPECT_EQ(first.Count(), 2U);
}

TEST(HdrHistogramTest, UniformDistributionWithOnePercentSpikesMeetsErrorLimit) {
  telemetry::HdrHistogram histogram;
  std::vector<std::uint64_t> samples;
  samples.reserve(kSampleCount);

  std::uint64_t state = 0x9E3779B97F4A7C15ULL;
  for (std::size_t i = 0; i < kSampleCount - kSpikeCount; ++i) {
    state = state * 6'364'136'223'846'793'005ULL + 1;
    const std::uint64_t value = 1'000U + state % 10'000'000U;
    histogram.RecordValue(value);
    samples.push_back(value);
  }
  for (std::size_t i = 0; i < kSpikeCount; ++i) {
    const std::uint64_t value =
        50'000'000U + (static_cast<std::uint64_t>(i) * 4'997U) % 50'000'000U;
    histogram.RecordValue(value);
    samples.push_back(value);
  }

  std::sort(samples.begin(), samples.end());
  ASSERT_EQ(histogram.Count(), kSampleCount);
  EXPECT_EQ(histogram.BucketCount(), telemetry::HdrHistogram::kBucketCount);
  EXPECT_EQ(histogram.Max(), samples.back());

  for (const double percentile : kAcceptancePercentiles) {
    const std::uint64_t expected =
        ExactPercentile(samples, percentile);
    const std::uint64_t actual =
        histogram.ValueAtPercentile(percentile);
    EXPECT_LE(RelativeError(actual, expected), 0.01)
        << "percentile=" << percentile
        << " expected=" << expected
        << " actual=" << actual;
  }
}

TEST(LatencyHistogramSetTest, DerivesThreeLatenciesFromStageMeta) {
  trading::TraceAndOrderMeta meta{};
  meta.ts_ingress_ns = 1'000;
  meta.ts_risk_ns = 1'100;
  meta.ts_match_ns = 1'250;
  meta.ts_egress_ns = 1'500;

  telemetry::LatencyHistogramSet histograms;
  histograms.Record(meta);

  EXPECT_EQ(histograms.Count(telemetry::LatencyMetric::kRisk), 1U);
  EXPECT_EQ(histograms.Count(telemetry::LatencyMetric::kMatch), 1U);
  EXPECT_EQ(histograms.Count(telemetry::LatencyMetric::kEndToEnd), 1U);

  std::ostringstream markdown;
  histograms.DumpReport(markdown);
  EXPECT_NE(markdown.str().find("| T_risk | 1 | 100 |"), std::string::npos);
  EXPECT_NE(markdown.str().find("| T_match | 1 | 150 |"), std::string::npos);
  EXPECT_NE(markdown.str().find("| T_e2e | 1 | 500 |"), std::string::npos);

  std::ostringstream csv;
  histograms.DumpCsv(csv);
  EXPECT_NE(csv.str().find("metric,count,p50_ns"), std::string::npos);
  EXPECT_NE(csv.str().find("T_risk,1,100,100,100,100,100,100"), std::string::npos);
  EXPECT_NE(csv.str().find("T_match,1,150,150,150,150,150,150"), std::string::npos);
  EXPECT_NE(csv.str().find("T_e2e,1,500,500,500,500,500,500"), std::string::npos);
  EXPECT_EQ(histograms.Count(telemetry::LatencyMetric::kRisk), 1U);
}

TEST(LatencyHistogramSetTest, IgnoresMissingOrReversedTimestamps) {
  trading::TraceAndOrderMeta meta{};
  meta.ts_ingress_ns = 500;
  meta.ts_risk_ns = 400;
  meta.ts_egress_ns = 700;

  telemetry::LatencyHistogramSet histograms;
  histograms.Record(meta);

  EXPECT_EQ(histograms.Count(telemetry::LatencyMetric::kRisk), 0U);
  EXPECT_EQ(histograms.Count(telemetry::LatencyMetric::kMatch), 0U);
  EXPECT_EQ(histograms.Count(telemetry::LatencyMetric::kEndToEnd), 1U);
}

TEST(LatencyHistogramSetTest, MergesResetsAndRejectsUnknownMetric) {
  telemetry::LatencyHistogramSet first;
  first.Record(telemetry::LatencyMetric::kRisk, 100);

  telemetry::LatencyHistogramSet second;
  second.Record(telemetry::LatencyMetric::kRisk, 200);
  second.Record(telemetry::LatencyMetric::kMatch, 300);
  first.Merge(second);

  EXPECT_EQ(first.Count(telemetry::LatencyMetric::kRisk), 2U);
  EXPECT_EQ(first.Count(telemetry::LatencyMetric::kMatch), 1U);

  const auto unknown =
      static_cast<telemetry::LatencyMetric>(255);
  first.Record(unknown, 999);
  EXPECT_EQ(first.Count(unknown), 0U);

  first.Reset();
  EXPECT_EQ(first.Count(telemetry::LatencyMetric::kRisk), 0U);
  EXPECT_EQ(first.Count(telemetry::LatencyMetric::kMatch), 0U);
  EXPECT_EQ(first.Count(telemetry::LatencyMetric::kEndToEnd), 0U);
}

TEST(HdrHistogramTest, ExportsMarkdownAndCsvReports) {
  telemetry::HdrHistogram histogram;
  histogram.RecordValue(100);
  histogram.RecordValue(200);
  histogram.RecordValue(300);
  histogram.RecordValue(400);

  std::ostringstream markdown;
  histogram.DumpReport(markdown);
  EXPECT_NE(
      markdown.str().find("| Metric | Count | P50 (ns) |"),
      std::string::npos);
  EXPECT_NE(
      markdown.str().find("| latency | 4 | 200 |"),
      std::string::npos);

  std::ostringstream csv;
  histogram.DumpCsv(csv);
  EXPECT_EQ(
      csv.str(),
      "metric,count,p50_ns,p90_ns,p99_ns,p99_9_ns,p99_99_ns,max_ns\n"
      "latency,4,200,400,400,400,400,400\n");
  EXPECT_EQ(histogram.Count(), 4U);
}

}  // namespace
