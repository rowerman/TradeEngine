#include <gtest/gtest.h>

#include <chrono>

#include "riskgate/common/sliding_window.h"

namespace {

using Clock = riskgate::SlidingWindowCounter::Clock;
using TimePoint = riskgate::SlidingWindowCounter::TimePoint;

TimePoint AtMilliseconds(std::int64_t milliseconds) {
  return TimePoint{} + std::chrono::milliseconds(milliseconds);
}

TEST(SlidingWindowCounterTest, EmptyWindowHasZeroCount) {
  const riskgate::SlidingWindowCounter counter(std::chrono::seconds(1));
  EXPECT_EQ(counter.Count(AtMilliseconds(100)), 0U);
}

TEST(SlidingWindowCounterTest, RecordsWithinSameBucket) {
  riskgate::SlidingWindowCounter counter(std::chrono::seconds(1));
  counter.Record(AtMilliseconds(100));
  counter.Record(AtMilliseconds(100));
  counter.Record(AtMilliseconds(101));

  EXPECT_EQ(counter.Count(AtMilliseconds(101)), 3U);
  EXPECT_EQ(counter.Count(AtMilliseconds(102)), 3U);
}

TEST(SlidingWindowCounterTest, ExpiresBucketExactlyAtWindowBoundary) {
  riskgate::SlidingWindowCounter counter(std::chrono::seconds(1));
  counter.Record(AtMilliseconds(100));
  counter.Record(AtMilliseconds(101));

  EXPECT_EQ(counter.Count(AtMilliseconds(1099)), 2U);
  EXPECT_EQ(counter.Count(AtMilliseconds(1100)), 1U);
}

TEST(SlidingWindowCounterTest, ReusesRingSlotAfterWindowAdvances) {
  riskgate::SlidingWindowCounter counter(std::chrono::milliseconds(3));
  counter.Record(AtMilliseconds(0));
  counter.Record(AtMilliseconds(1));
  counter.Record(AtMilliseconds(2));
  EXPECT_EQ(counter.Count(AtMilliseconds(2)), 3U);

  counter.Record(AtMilliseconds(3));
  EXPECT_EQ(counter.Count(AtMilliseconds(3)), 3U);
  EXPECT_EQ(counter.Count(AtMilliseconds(4)), 2U);
}

TEST(SlidingWindowCounterTest, LargeTimeJumpExpiresAllOldBuckets) {
  riskgate::SlidingWindowCounter counter(std::chrono::seconds(1));
  counter.Record(AtMilliseconds(100));

  EXPECT_EQ(counter.Count(AtMilliseconds(100'000)), 0U);
  counter.Record(AtMilliseconds(100'000));
  EXPECT_EQ(counter.Count(AtMilliseconds(100'000)), 1U);
}

TEST(SlidingWindowCounterTest, ResetClearsAllBuckets) {
  riskgate::SlidingWindowCounter counter(std::chrono::seconds(1));
  counter.Record(AtMilliseconds(10));
  counter.Record(AtMilliseconds(11));

  counter.Reset();

  EXPECT_EQ(counter.Count(AtMilliseconds(11)), 0U);
}

TEST(SlidingWindowCounterTest, RejectsNonPositiveWindow) {
  EXPECT_THROW(riskgate::SlidingWindowCounter(std::chrono::milliseconds(0)),
               std::invalid_argument);
  EXPECT_THROW(riskgate::SlidingWindowCounter(std::chrono::milliseconds(-1)),
               std::invalid_argument);
}

}  // namespace
