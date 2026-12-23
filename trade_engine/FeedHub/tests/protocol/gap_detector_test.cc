#include <cstdint>
#include <limits>
#include <stdexcept>

#include <gtest/gtest.h>

#include "feedhub/protocol/gap_detector.h"

namespace {

TEST(GapDetectorTest, RejectsZeroFirstSequence) {
  EXPECT_THROW(feedhub::GapDetector{0}, std::invalid_argument);
}

TEST(GapDetectorTest, ConsecutiveSequencesAdvanceExpectedSequence) {
  feedhub::GapDetector detector;

  EXPECT_EQ(detector.expected_seq(), 1U);
  EXPECT_EQ(detector.OnSequence(1), feedhub::GapStatus::kInOrder);
  EXPECT_EQ(detector.OnSequence(2), feedhub::GapStatus::kInOrder);
  EXPECT_EQ(detector.OnSequence(3), feedhub::GapStatus::kInOrder);
  EXPECT_EQ(detector.expected_seq(), 4U);
}

TEST(GapDetectorTest, DuplicateDoesNotAdvanceExpectedSequence) {
  feedhub::GapDetector detector;

  EXPECT_EQ(detector.OnSequence(1), feedhub::GapStatus::kInOrder);
  EXPECT_EQ(detector.OnSequence(2), feedhub::GapStatus::kInOrder);
  EXPECT_EQ(detector.OnSequence(2), feedhub::GapStatus::kDuplicate);
  EXPECT_EQ(detector.expected_seq(), 3U);
  EXPECT_EQ(detector.OnSequence(3), feedhub::GapStatus::kInOrder);
}

TEST(GapDetectorTest, GapIsReportedOnceThenSequenceResynchronizes) {
  feedhub::GapDetector detector;

  EXPECT_EQ(detector.OnSequence(1), feedhub::GapStatus::kInOrder);
  EXPECT_EQ(detector.OnSequence(4), feedhub::GapStatus::kGapDetected);
  EXPECT_EQ(detector.expected_seq(), 5U);
  EXPECT_EQ(detector.OnSequence(5), feedhub::GapStatus::kInOrder);
  EXPECT_EQ(detector.expected_seq(), 6U);
}

TEST(GapDetectorTest, LateSequenceIsReportedAsDuplicate) {
  feedhub::GapDetector detector{10};

  EXPECT_EQ(detector.OnSequence(10), feedhub::GapStatus::kInOrder);
  EXPECT_EQ(detector.OnSequence(13), feedhub::GapStatus::kGapDetected);
  EXPECT_EQ(detector.OnSequence(12), feedhub::GapStatus::kDuplicate);
  EXPECT_EQ(detector.expected_seq(), 14U);
  EXPECT_EQ(detector.OnSequence(14), feedhub::GapStatus::kInOrder);
}

TEST(GapDetectorTest, MaximumSequenceDoesNotWrap) {
  constexpr auto kMax = std::numeric_limits<std::uint64_t>::max();
  feedhub::GapDetector detector{kMax - 1};

  EXPECT_EQ(detector.OnSequence(kMax - 1), feedhub::GapStatus::kInOrder);
  EXPECT_EQ(detector.expected_seq(), kMax);
  EXPECT_EQ(detector.OnSequence(kMax), feedhub::GapStatus::kInOrder);
  EXPECT_EQ(detector.expected_seq(), kMax);
  EXPECT_EQ(detector.OnSequence(kMax), feedhub::GapStatus::kDuplicate);
}

}  // namespace

