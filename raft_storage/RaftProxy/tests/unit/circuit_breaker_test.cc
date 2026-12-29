#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <stdexcept>
#include <thread>
#include <vector>

#include "raftproxy/storage_client/circuit_breaker.h"

namespace raftproxy {
namespace {

CircuitBreakerOptions MakeOptions(uint32_t failure_threshold,
                                  uint64_t open_duration_ms = 10,
                                  uint32_t half_open_max_calls = 1) {
  CircuitBreakerOptions options;
  options.failure_threshold = failure_threshold;
  options.open_duration_ms = open_duration_ms;
  options.half_open_max_calls = half_open_max_calls;
  return options;
}

TEST(CircuitBreakerTest, RejectsInvalidOptions) {
  EXPECT_THROW(CircuitBreaker(MakeOptions(0)),
               std::invalid_argument);
  EXPECT_THROW(CircuitBreaker(MakeOptions(1, 0)),
               std::invalid_argument);
  EXPECT_THROW(CircuitBreaker(MakeOptions(1, 10, 0)),
               std::invalid_argument);
}

TEST(CircuitBreakerTest, OpensAfterConsecutiveFailures) {
  CircuitBreaker breaker(MakeOptions(2, 100));
  EXPECT_EQ(breaker.state(), CircuitState::kClosed);
  EXPECT_TRUE(breaker.AllowRequest());

  breaker.RecordFailure();
  EXPECT_EQ(breaker.state(), CircuitState::kClosed);
  EXPECT_TRUE(breaker.AllowRequest());

  breaker.RecordFailure();
  EXPECT_EQ(breaker.state(), CircuitState::kOpen);
  EXPECT_FALSE(breaker.AllowRequest());
}

TEST(CircuitBreakerTest, SuccessResetsClosedFailureCount) {
  CircuitBreaker breaker(MakeOptions(2));
  EXPECT_TRUE(breaker.AllowRequest());
  breaker.RecordFailure();
  EXPECT_TRUE(breaker.AllowRequest());
  breaker.RecordSuccess();
  EXPECT_TRUE(breaker.AllowRequest());

  breaker.RecordFailure();
  EXPECT_EQ(breaker.state(), CircuitState::kClosed);
  breaker.RecordFailure();
  EXPECT_EQ(breaker.state(), CircuitState::kOpen);
}

TEST(CircuitBreakerTest, HalfOpenLimitsProbesAndClosesOnSuccess) {
  CircuitBreaker breaker(MakeOptions(1, 5));
  EXPECT_TRUE(breaker.AllowRequest());
  breaker.RecordFailure();
  ASSERT_EQ(breaker.state(), CircuitState::kOpen);
  EXPECT_FALSE(breaker.AllowRequest());

  std::this_thread::sleep_for(std::chrono::milliseconds(15));
  EXPECT_EQ(breaker.state(), CircuitState::kHalfOpen);
  EXPECT_TRUE(breaker.AllowRequest());
  EXPECT_FALSE(breaker.AllowRequest());

  breaker.RecordSuccess();
  EXPECT_EQ(breaker.state(), CircuitState::kClosed);
  EXPECT_TRUE(breaker.AllowRequest());
}

TEST(CircuitBreakerTest, HalfOpenFailureReopensAndRestartsTimer) {
  CircuitBreaker breaker(MakeOptions(1, 5));
  EXPECT_TRUE(breaker.AllowRequest());
  breaker.RecordFailure();

  std::this_thread::sleep_for(std::chrono::milliseconds(15));
  ASSERT_EQ(breaker.state(), CircuitState::kHalfOpen);
  EXPECT_TRUE(breaker.AllowRequest());
  breaker.RecordFailure();
  EXPECT_EQ(breaker.state(), CircuitState::kOpen);
  EXPECT_FALSE(breaker.AllowRequest());

  std::this_thread::sleep_for(std::chrono::milliseconds(15));
  EXPECT_EQ(breaker.state(), CircuitState::kHalfOpen);
}

TEST(CircuitBreakerTest, LateSuccessDoesNotCloseOpenCircuit) {
  CircuitBreaker breaker(MakeOptions(1, 20));
  EXPECT_TRUE(breaker.AllowRequest());
  breaker.RecordFailure();
  breaker.RecordSuccess();

  EXPECT_EQ(breaker.state(), CircuitState::kOpen);
  EXPECT_FALSE(breaker.AllowRequest());
}

TEST(CircuitBreakerTest, SnapshotTracksCountersAcrossStates) {
  CircuitBreaker breaker(MakeOptions(2, 5, 1));
  CircuitBreakerSnapshot snapshot = breaker.GetSnapshot();
  EXPECT_EQ(snapshot.state, CircuitState::kClosed);
  EXPECT_EQ(snapshot.consecutive_failures, 0U);
  EXPECT_EQ(snapshot.half_open_in_flight, 0U);
  EXPECT_EQ(snapshot.total_successes, 0U);
  EXPECT_EQ(snapshot.total_failures, 0U);
  EXPECT_EQ(snapshot.total_rejected, 0U);
  EXPECT_EQ(snapshot.open_transitions, 0U);

  EXPECT_TRUE(breaker.AllowRequest());
  breaker.RecordSuccess();
  snapshot = breaker.GetSnapshot();
  EXPECT_EQ(snapshot.total_successes, 1U);
  EXPECT_EQ(snapshot.consecutive_failures, 0U);

  EXPECT_TRUE(breaker.AllowRequest());
  breaker.RecordFailure();
  EXPECT_TRUE(breaker.AllowRequest());
  breaker.RecordFailure();
  snapshot = breaker.GetSnapshot();
  EXPECT_EQ(snapshot.state, CircuitState::kOpen);
  EXPECT_EQ(snapshot.consecutive_failures, 2U);
  EXPECT_EQ(snapshot.total_failures, 2U);
  EXPECT_EQ(snapshot.open_transitions, 1U);

  EXPECT_FALSE(breaker.AllowRequest());
  snapshot = breaker.GetSnapshot();
  EXPECT_EQ(snapshot.total_rejected, 1U);

  std::this_thread::sleep_for(std::chrono::milliseconds(15));
  snapshot = breaker.GetSnapshot();
  EXPECT_EQ(snapshot.state, CircuitState::kHalfOpen);
  EXPECT_EQ(breaker.state(), CircuitState::kHalfOpen);

  EXPECT_TRUE(breaker.AllowRequest());
  snapshot = breaker.GetSnapshot();
  EXPECT_EQ(snapshot.state, CircuitState::kHalfOpen);
  EXPECT_EQ(snapshot.half_open_in_flight, 1U);
  EXPECT_FALSE(breaker.AllowRequest());
  snapshot = breaker.GetSnapshot();
  EXPECT_EQ(snapshot.total_rejected, 2U);

  breaker.RecordFailure();
  snapshot = breaker.GetSnapshot();
  EXPECT_EQ(snapshot.state, CircuitState::kOpen);
  EXPECT_EQ(snapshot.open_transitions, 2U);
  EXPECT_EQ(snapshot.total_failures, 3U);

  std::this_thread::sleep_for(std::chrono::milliseconds(15));
  EXPECT_TRUE(breaker.AllowRequest());
  breaker.RecordSuccess();
  snapshot = breaker.GetSnapshot();
  EXPECT_EQ(snapshot.state, CircuitState::kClosed);
  EXPECT_EQ(snapshot.half_open_in_flight, 0U);
  EXPECT_EQ(snapshot.total_successes, 2U);
  EXPECT_EQ(snapshot.consecutive_failures, 0U);
}

TEST(CircuitBreakerTest, ConcurrentSnapshotAndTransitions) {
  CircuitBreaker breaker(MakeOptions(2, 1, 1));
  constexpr int kThreads = 4;
  constexpr int kIterations = 2000;
  std::atomic<bool> stop{false};
  std::atomic<uint64_t> allowed_total{0};
  std::thread reader([&] {
    while (!stop.load(std::memory_order_acquire)) {
      CircuitBreakerSnapshot snapshot = breaker.GetSnapshot();
      EXPECT_LE(snapshot.half_open_in_flight, 1U);
    }
  });

  std::vector<std::thread> workers;
  workers.reserve(kThreads);
  for (int i = 0; i < kThreads; ++i) {
    workers.emplace_back([&breaker, &allowed_total] {
      for (int j = 0; j < kIterations; ++j) {
        if (!breaker.AllowRequest()) {
          continue;
        }
        allowed_total.fetch_add(1, std::memory_order_relaxed);
        if ((j % 4) == 0) {
          breaker.RecordSuccess();
        } else {
          breaker.RecordFailure();
        }
      }
    });
  }
  for (std::thread& worker : workers) {
    worker.join();
  }
  stop.store(true, std::memory_order_release);
  reader.join();

  CircuitBreakerSnapshot snapshot = breaker.GetSnapshot();
  EXPECT_EQ(snapshot.total_successes + snapshot.total_failures,
            allowed_total.load(std::memory_order_relaxed));
  EXPECT_GT(snapshot.total_rejected, 0U);
  EXPECT_GT(snapshot.open_transitions, 0U);
}

}  // namespace
}  // namespace raftproxy
