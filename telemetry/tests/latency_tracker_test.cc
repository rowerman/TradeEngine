#include "telemetry/latency_tracker.h"

#include <gtest/gtest.h>

#include <cstdint>

namespace {

constexpr std::uint8_t kInvalidStage = 255;

TEST(LatencyTrackerTest, WritesEachStageToItsOwnField) {
  trading::TraceAndOrderMeta meta{};
  meta.seq_no = 17;
  meta.term_epoch = 3;
  meta.event_type = 9;

  telemetry::RecordStage(meta, telemetry::Stage::kIngress, 101);
  telemetry::RecordStage(meta, telemetry::Stage::kRisk, 202);
  telemetry::RecordStage(meta, telemetry::Stage::kMatch, 303);
  telemetry::RecordStage(meta, telemetry::Stage::kEgress, 404);

  EXPECT_EQ(meta.ts_ingress_ns, 101U);
  EXPECT_EQ(meta.ts_risk_ns, 202U);
  EXPECT_EQ(meta.ts_match_ns, 303U);
  EXPECT_EQ(meta.ts_egress_ns, 404U);
  EXPECT_EQ(meta.seq_no, 17U);
  EXPECT_EQ(meta.term_epoch, 3U);
  EXPECT_EQ(meta.event_type, 9U);
}

TEST(LatencyTrackerTest, DefaultClockWritesNonDecreasingStageTimestamps) {
  trading::TraceAndOrderMeta meta{};
  const telemetry::LatencyTracker tracker;

  tracker.RecordStage(meta, telemetry::Stage::kIngress);
  tracker.RecordStage(meta, telemetry::Stage::kRisk);
  tracker.RecordStage(meta, telemetry::Stage::kMatch);
  tracker.RecordStage(meta, telemetry::Stage::kEgress);

  EXPECT_GT(meta.ts_ingress_ns, 0U);
  EXPECT_GE(meta.ts_risk_ns, meta.ts_ingress_ns);
  EXPECT_GE(meta.ts_match_ns, meta.ts_risk_ns);
  EXPECT_GE(meta.ts_egress_ns, meta.ts_match_ns);
}

TEST(LatencyTrackerTest, IgnoresUnknownStage) {
  trading::TraceAndOrderMeta meta{};
  meta.ts_ingress_ns = 11;
  meta.ts_risk_ns = 22;
  meta.ts_match_ns = 33;
  meta.ts_egress_ns = 44;
  const telemetry::LatencyTracker tracker;

  telemetry::RecordStage(
      meta,
      static_cast<telemetry::Stage>(kInvalidStage),
      999);

  EXPECT_EQ(meta.ts_ingress_ns, 11U);
  EXPECT_EQ(meta.ts_risk_ns, 22U);
  EXPECT_EQ(meta.ts_match_ns, 33U);
  EXPECT_EQ(meta.ts_egress_ns, 44U);
}

TEST(LatencyTrackerTest, InvalidTscCalibrationUsesFallbackClock) {
  trading::TraceAndOrderMeta meta{};
  const telemetry::LatencyTracker tracker{telemetry::TscCalibration{}};

  tracker.RecordStage(meta, telemetry::Stage::kIngress);

  EXPECT_GT(meta.ts_ingress_ns, 0U);
}

TEST(LatencyTrackerTest, FreeRecordStageUsesDefaultClock) {
  trading::TraceAndOrderMeta meta{};

  telemetry::RecordStage(meta, telemetry::Stage::kMatch);

  EXPECT_GT(meta.ts_match_ns, 0U);
}

}  // namespace
