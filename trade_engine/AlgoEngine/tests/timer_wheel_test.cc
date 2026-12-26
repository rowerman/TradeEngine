#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <numeric>
#include <random>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "algo/interfaces.h"
#include "algo/timer_wheel.h"

namespace {

using algo::HierarchicalTimerWheel;
using algo::IClock;
using algo::kInvalidTimerId;
using algo::TimerId;
using algo::TimestampMs;

static_assert(HierarchicalTimerWheel::WheelMemoryBytes() < 100u * 1024u);
static_assert(HierarchicalTimerWheel::kL0Slots == 1000);
static_assert(HierarchicalTimerWheel::kL1Slots == 60);
static_assert(HierarchicalTimerWheel::kL2Slots == 1440);

class FakeClock final : public IClock {
 public:
  explicit FakeClock(TimestampMs start = 0) noexcept : now_ms(start) {}
  TimestampMs NowMs() const noexcept override { return now_ms; }
  TimestampMs now_ms;
};

TEST(HierarchicalTimerWheelTest, MemoryFootprintBelow100KiB) {
  EXPECT_EQ(HierarchicalTimerWheel::WheelMemoryBytes(), 10'000u);
  EXPECT_LT(HierarchicalTimerWheel::WheelMemoryBytes(), 100u * 1024u);
}

TEST(HierarchicalTimerWheelTest, ConstructionAndClockInjection) {
  HierarchicalTimerWheel default_wheel;
  EXPECT_EQ(default_wheel.CurrentMs(), 0);
  EXPECT_EQ(default_wheel.ActiveCount(), 0u);
  // Advance without an injected clock is a no-op.
  EXPECT_EQ(default_wheel.Advance(), 0u);
  EXPECT_EQ(default_wheel.CurrentMs(), 0);

  HierarchicalTimerWheel start_wheel(12'345);
  EXPECT_EQ(start_wheel.CurrentMs(), 12'345);

  FakeClock clock(7'000);
  HierarchicalTimerWheel clock_wheel(clock);
  EXPECT_EQ(clock_wheel.CurrentMs(), 7'000);
  clock.now_ms = 9'000;
  EXPECT_EQ(clock_wheel.Advance(), 0u);
  EXPECT_EQ(clock_wheel.CurrentMs(), 9'000);

  // A large jump with no timers is cheap and simply updates time.
  EXPECT_EQ(clock_wheel.AdvanceTo(86'400'000), 0u);
  EXPECT_EQ(clock_wheel.CurrentMs(), 86'400'000);
}

TEST(HierarchicalTimerWheelTest, ScheduleAfterScheduleAtAndAdvance) {
  FakeClock clock(1'000);
  HierarchicalTimerWheel wheel(clock);
  std::vector<std::pair<TimerId, TimestampMs>> fired;

  const TimerId id_after = wheel.ScheduleAfter(5, [&](TimerId id) {
    fired.emplace_back(id, wheel.CurrentMs());
  });
  ASSERT_NE(id_after, kInvalidTimerId);
  EXPECT_EQ(wheel.ActiveCount(), 1u);

  EXPECT_EQ(wheel.AdvanceTo(1'004), 0u);
  EXPECT_TRUE(fired.empty());

  clock.now_ms = 1'005;
  EXPECT_EQ(wheel.Advance(), 1u);
  EXPECT_EQ(wheel.CurrentMs(), 1'005);
  ASSERT_EQ(fired.size(), 1u);
  EXPECT_EQ(fired[0].first, id_after);
  EXPECT_EQ(fired[0].second, 1'005);
  EXPECT_EQ(wheel.ActiveCount(), 0u);

  const TimerId id_at = wheel.ScheduleAt(1'200, [&](TimerId id) {
    fired.emplace_back(id, wheel.CurrentMs());
  });
  clock.now_ms = 1'199;
  EXPECT_EQ(wheel.Advance(), 0u);
  clock.now_ms = 1'250;
  EXPECT_EQ(wheel.Advance(), 1u);
  ASSERT_EQ(fired.size(), 2u);
  EXPECT_EQ(fired[1].first, id_at);
  EXPECT_EQ(fired[1].second, 1'200);

  // Negative delay clamps to 0; zero-delay timers fire on AdvanceTo(now).
  const TimerId id_neg = wheel.ScheduleAfter(-50, [&](TimerId id) {
    fired.emplace_back(id, wheel.CurrentMs());
  });
  EXPECT_EQ(wheel.AdvanceTo(1'250), 1u);
  ASSERT_EQ(fired.size(), 3u);
  EXPECT_EQ(fired[2].first, id_neg);
  EXPECT_EQ(fired[2].second, 1'250);

  const TimerId id_zero = wheel.ScheduleAfter(0, [&](TimerId id) {
    fired.emplace_back(id, wheel.CurrentMs());
  });
  EXPECT_EQ(wheel.ActiveCount(), 1u);
  EXPECT_EQ(wheel.AdvanceTo(1'250), 1u);
  ASSERT_EQ(fired.size(), 4u);
  EXPECT_EQ(fired[3].first, id_zero);
  EXPECT_EQ(fired[3].second, 1'250);

  // Past ScheduleAt is due immediately at the current wheel time.
  const TimerId id_past = wheel.ScheduleAt(1'000, [&](TimerId id) {
    fired.emplace_back(id, wheel.CurrentMs());
  });
  EXPECT_EQ(wheel.AdvanceTo(1'400), 1u);
  ASSERT_EQ(fired.size(), 5u);
  EXPECT_EQ(fired[4].first, id_past);
  EXPECT_EQ(fired[4].second, 1'250);
  EXPECT_EQ(wheel.CurrentMs(), 1'400);
  EXPECT_EQ(wheel.ActiveCount(), 0u);
}

TEST(HierarchicalTimerWheelTest, ExactMsSecondAndMinuteCascade) {
  HierarchicalTimerWheel wheel(0);
  constexpr std::size_t kCount = 6;
  const TimestampMs expiries[kCount] = {999, 1'000, 1'001, 59'999, 60'000,
                                        65'500};
  std::vector<TimestampMs> fired_at(kCount, -1);
  std::vector<std::size_t> fire_count(kCount, 0);

  for (std::size_t i = 0; i < kCount; ++i) {
    wheel.ScheduleAfter(expiries[i], [&, i](TimerId) {
      ++fire_count[i];
      fired_at[i] = wheel.CurrentMs();
    });
  }
  EXPECT_EQ(wheel.ActiveCount(), kCount);

  EXPECT_EQ(wheel.AdvanceTo(998), 0u);
  EXPECT_EQ(wheel.AdvanceTo(999), 1u);
  EXPECT_EQ(wheel.AdvanceTo(1'000), 1u);  // L1 -> L0 cascade at second boundary
  EXPECT_EQ(wheel.AdvanceTo(1'001), 1u);
  EXPECT_EQ(wheel.AdvanceTo(59'999), 1u);
  EXPECT_EQ(wheel.AdvanceTo(60'000), 1u);  // L2 -> L1 -> L0 at minute boundary
  EXPECT_EQ(wheel.AdvanceTo(65'500), 1u);
  EXPECT_EQ(wheel.ActiveCount(), 0u);

  for (std::size_t i = 0; i < kCount; ++i) {
    EXPECT_EQ(fire_count[i], 1u) << "timer " << i;
    EXPECT_EQ(fired_at[i], expiries[i]) << "timer " << i;
  }
}

TEST(HierarchicalTimerWheelTest, MultiHourJumpFiresAtExactTimes) {
  HierarchicalTimerWheel wheel(0);
  const TimestampMs expiries[] = {3'600'000, 10'800'250, 18'000'000,
                                  21'600'000};
  std::vector<TimestampMs> fired_at(std::size(expiries), -1);
  for (std::size_t i = 0; i < std::size(expiries); ++i) {
    wheel.ScheduleAfter(expiries[i], [&, i](TimerId) {
      fired_at[i] = wheel.CurrentMs();
    });
  }

  EXPECT_EQ(wheel.AdvanceTo(2 * 3'600'000), 1u);
  EXPECT_EQ(wheel.AdvanceTo(4 * 3'600'000), 1u);
  EXPECT_EQ(wheel.AdvanceTo(6 * 3'600'000), 2u);

  for (std::size_t i = 0; i < std::size(expiries); ++i) {
    EXPECT_EQ(fired_at[i], expiries[i]) << "timer " << i;
  }
  EXPECT_EQ(wheel.ActiveCount(), 0u);
  EXPECT_EQ(wheel.CurrentMs(), 21'600'000);
}

TEST(HierarchicalTimerWheelTest, TimersBeyond24HoursFireExactly) {
  HierarchicalTimerWheel wheel(0);
  constexpr TimestampMs kHour = 3'600'000;
  const TimestampMs expiries[] = {24 * kHour, 24 * kHour + 1, 25 * kHour,
                                  49 * kHour};
  std::vector<TimestampMs> fired_order;
  for (const TimestampMs expiry : expiries) {
    wheel.ScheduleAt(expiry, [&](TimerId) {
      fired_order.push_back(wheel.CurrentMs());
    });
  }

  // Force an L2 cascade at the 1-hour/2-hour marks: the 25h timer shares an L2
  // slot with an earlier slot pass, and must not fire prematurely.
  EXPECT_EQ(wheel.AdvanceTo(2 * kHour), 0u);
  EXPECT_TRUE(fired_order.empty());
  EXPECT_EQ(wheel.AdvanceTo(24 * kHour - 1), 0u);
  EXPECT_EQ(wheel.AdvanceTo(24 * kHour), 1u);
  EXPECT_EQ(wheel.AdvanceTo(25 * kHour - 1), 1u);  // 24h+1 fires in between
  EXPECT_EQ(wheel.AdvanceTo(25 * kHour), 1u);
  EXPECT_EQ(wheel.AdvanceTo(49 * kHour - 1), 0u);
  EXPECT_EQ(wheel.AdvanceTo(49 * kHour), 1u);
  EXPECT_EQ(wheel.ActiveCount(), 0u);

  ASSERT_EQ(fired_order.size(), std::size(expiries));
  for (std::size_t i = 0; i < std::size(expiries); ++i) {
    EXPECT_EQ(fired_order[i], expiries[i]) << "timer " << i;
  }

  // Single large jump past the horizon still fires at exact expire_ms.
  HierarchicalTimerWheel jump_wheel(0);
  TimestampMs jumped_at = -1;
  jump_wheel.ScheduleAfter(25 * kHour + 123, [&](TimerId) {
    jumped_at = jump_wheel.CurrentMs();
  });
  EXPECT_EQ(jump_wheel.AdvanceTo(26 * kHour), 1u);
  EXPECT_EQ(jumped_at, 25 * kHour + 123);
  EXPECT_EQ(jump_wheel.CurrentMs(), 26 * kHour);
}

TEST(HierarchicalTimerWheelTest, BackwardAdvanceIsNoOp) {
  HierarchicalTimerWheel wheel(5'000);
  std::vector<TimestampMs> fired_at;
  wheel.ScheduleAt(6'000, [&](TimerId) { fired_at.push_back(wheel.CurrentMs()); });
  wheel.ScheduleAt(4'000, [&](TimerId) { fired_at.push_back(wheel.CurrentMs()); });

  EXPECT_EQ(wheel.ActiveCount(), 2u);
  EXPECT_EQ(wheel.AdvanceTo(4'999), 0u);
  EXPECT_EQ(wheel.CurrentMs(), 5'000);
  EXPECT_TRUE(fired_at.empty());
  EXPECT_EQ(wheel.ActiveCount(), 2u);

  EXPECT_EQ(wheel.AdvanceTo(5'000), 1u);  // due-at-5000 timer fires now
  EXPECT_EQ(wheel.CurrentMs(), 5'000);
  ASSERT_EQ(fired_at.size(), 1u);
  EXPECT_EQ(fired_at[0], 5'000);

  EXPECT_EQ(wheel.AdvanceTo(6'000), 1u);
  ASSERT_EQ(fired_at.size(), 2u);
  EXPECT_EQ(fired_at[1], 6'000);
  EXPECT_EQ(wheel.ActiveCount(), 0u);

  EXPECT_EQ(wheel.AdvanceTo(1'000), 0u);
  EXPECT_EQ(wheel.CurrentMs(), 6'000);
}

TEST(HierarchicalTimerWheelTest, CancelSemanticsAndStaleIds) {
  HierarchicalTimerWheel wheel(0);
  int fired = 0;

  const TimerId id1 = wheel.ScheduleAfter(100, [&](TimerId) { ++fired; });
  EXPECT_TRUE(wheel.Cancel(id1));
  EXPECT_EQ(wheel.ActiveCount(), 0u);
  EXPECT_FALSE(wheel.Cancel(id1));  // double cancel
  EXPECT_EQ(wheel.AdvanceTo(200), 0u);
  EXPECT_EQ(fired, 0);

  EXPECT_FALSE(wheel.Cancel(kInvalidTimerId));
  EXPECT_FALSE(wheel.Cancel(123'456'789));

  const TimerId id2 = wheel.ScheduleAfter(200, [&](TimerId) { ++fired; });
  EXPECT_EQ(wheel.AdvanceTo(399), 0u);
  EXPECT_EQ(wheel.AdvanceTo(400), 1u);  // fires at 200 + 200
  EXPECT_FALSE(wheel.Cancel(id2));      // cancel after fire
  EXPECT_EQ(fired, 1);

  // Handle reuse must not let a stale TimerId cancel or fire the new timer.
  const TimerId id3 = wheel.ScheduleAfter(50, [&](TimerId) { ++fired; });
  EXPECT_TRUE(wheel.Cancel(id3));
  TimerId fired_id = kInvalidTimerId;
  const TimerId id4 = wheel.ScheduleAfter(10, [&](TimerId id) {
    fired_id = id;
    ++fired;
  });
  EXPECT_NE(id4, id3);
  EXPECT_FALSE(wheel.Cancel(id3));
  EXPECT_EQ(wheel.AdvanceTo(410), 1u);
  EXPECT_EQ(fired_id, id4);
  EXPECT_EQ(fired, 2);
  EXPECT_EQ(wheel.ActiveCount(), 0u);
}

TEST(HierarchicalTimerWheelTest, CallbackCancelsOtherTimerDueSameTick) {
  HierarchicalTimerWheel wheel(0);
  std::vector<TimerId> fired_ids;
  TimerId target_id = kInvalidTimerId;
  bool cancel_result = false;

  // Both land in the same L1 slot; FIFO cascade order means the canceller
  // (scheduled first) runs first at expire=1500.
  const TimerId canceller_id = wheel.ScheduleAfter(1'500, [&](TimerId id) {
    fired_ids.push_back(id);
    cancel_result = wheel.Cancel(target_id);
  });
  target_id = wheel.ScheduleAfter(1'500, [&](TimerId id) {
    fired_ids.push_back(id);
  });
  ASSERT_NE(target_id, kInvalidTimerId);
  EXPECT_EQ(wheel.ActiveCount(), 2u);

  EXPECT_EQ(wheel.AdvanceTo(1'500), 1u);
  EXPECT_TRUE(cancel_result);
  ASSERT_EQ(fired_ids.size(), 1u);
  EXPECT_EQ(fired_ids[0], canceller_id);
  EXPECT_EQ(wheel.ActiveCount(), 0u);
  EXPECT_FALSE(wheel.Cancel(target_id));
}

TEST(HierarchicalTimerWheelTest, CallbackCancelsOtherDueTimerInDueList) {
  HierarchicalTimerWheel wheel(0);
  std::vector<TimerId> fired_ids;
  TimerId target_id = kInvalidTimerId;
  bool cancel_result = false;

  // Delay 0 due-list entries are LIFO; schedule target first so the canceller
  // sits at the head and fires first.
  target_id = wheel.ScheduleAfter(0, [&](TimerId id) { fired_ids.push_back(id); });
  const TimerId canceller_id = wheel.ScheduleAfter(0, [&](TimerId id) {
    fired_ids.push_back(id);
    cancel_result = wheel.Cancel(target_id);
  });

  EXPECT_EQ(wheel.AdvanceTo(0), 1u);
  EXPECT_TRUE(cancel_result);
  ASSERT_EQ(fired_ids.size(), 1u);
  EXPECT_EQ(fired_ids[0], canceller_id);
  EXPECT_EQ(wheel.ActiveCount(), 0u);
}

TEST(HierarchicalTimerWheelTest, CallbackCancelsItself) {
  HierarchicalTimerWheel wheel(0);
  bool self_cancel_result = true;
  TimerId fired_id = kInvalidTimerId;

  const TimerId id = wheel.ScheduleAfter(10, [&](TimerId timer_id) {
    fired_id = timer_id;
    self_cancel_result = wheel.Cancel(timer_id);
  });

  EXPECT_EQ(wheel.AdvanceTo(10), 1u);
  EXPECT_EQ(fired_id, id);
  EXPECT_FALSE(self_cancel_result);
  EXPECT_FALSE(wheel.Cancel(id));
  EXPECT_EQ(wheel.ActiveCount(), 0u);
}

TEST(HierarchicalTimerWheelTest, CallbackSchedulesNewTimers) {
  HierarchicalTimerWheel wheel(0);
  std::vector<std::pair<std::string, TimestampMs>> events;

  wheel.ScheduleAfter(100, [&](TimerId) {
    events.emplace_back("root", wheel.CurrentMs());
    wheel.ScheduleAfter(0, [&](TimerId) {
      events.emplace_back("zero", wheel.CurrentMs());
    });
    wheel.ScheduleAfter(500, [&](TimerId) {
      events.emplace_back("later", wheel.CurrentMs());
    });
  });
  EXPECT_EQ(wheel.ActiveCount(), 1u);

  // Root fires at 100 and schedules a 0-delay timer, which fires in the same
  // AdvanceTo call at tick 100.
  EXPECT_EQ(wheel.AdvanceTo(100), 2u);
  EXPECT_EQ(events.size(), 2u);
  EXPECT_EQ(events[0].first, "root");
  EXPECT_EQ(events[0].second, 100);
  EXPECT_EQ(events[1].first, "zero");
  EXPECT_EQ(events[1].second, 100);
  EXPECT_EQ(wheel.ActiveCount(), 1u);

  EXPECT_EQ(wheel.AdvanceTo(599), 0u);
  EXPECT_EQ(wheel.AdvanceTo(600), 1u);
  ASSERT_EQ(events.size(), 3u);
  EXPECT_EQ(events[2].first, "later");
  EXPECT_EQ(events[2].second, 600);
  EXPECT_EQ(wheel.ActiveCount(), 0u);
}

TEST(HierarchicalTimerWheelTest, TenThousandRandomTimersWithCancellations) {
  constexpr std::size_t kTimerCount = 10'000;
  constexpr std::size_t kCancelCount = 5'000;
  constexpr TimestampMs kHorizonMs = 86'400'000;

  std::mt19937_64 rng(0x5EED1234ULL);
  HierarchicalTimerWheel wheel(0);

  std::vector<TimerId> ids(kTimerCount, kInvalidTimerId);
  std::vector<TimestampMs> expected_ms(kTimerCount, 0);
  std::vector<std::size_t> fire_count(kTimerCount, 0);
  std::vector<TimestampMs> fired_at_ms(kTimerCount, -1);

  for (std::size_t i = 0; i < kTimerCount; ++i) {
    const std::uint64_t bucket = rng() % 3u;
    TimestampMs delay = 0;
    if (bucket == 0u) {
      delay = static_cast<TimestampMs>(rng() % 1'000u);
    } else if (bucket == 1u) {
      delay = 1'000 + static_cast<TimestampMs>(rng() % 59'000u);
    } else {
      delay =
          60'000 + static_cast<TimestampMs>(rng() % (kHorizonMs - 60'000));
    }
    expected_ms[i] = delay;

    auto cb = [i, &wheel, &fire_count, &fired_at_ms](TimerId) {
      ++fire_count[i];
      fired_at_ms[i] = wheel.CurrentMs();
    };
    if ((i & 1u) == 0u) {
      ids[i] = wheel.ScheduleAfter(delay, std::move(cb));
    } else {
      ids[i] = wheel.ScheduleAt(delay, std::move(cb));
    }
  }
  EXPECT_EQ(wheel.ActiveCount(), kTimerCount);

  std::vector<std::size_t> order(kTimerCount);
  std::iota(order.begin(), order.end(), std::size_t{0});
  std::shuffle(order.begin(), order.end(), rng);

  std::vector<bool> cancelled(kTimerCount, false);
  for (std::size_t k = 0; k < kCancelCount; ++k) {
    const std::size_t idx = order[k];
    EXPECT_TRUE(wheel.Cancel(ids[idx])) << "cancel index " << idx;
    EXPECT_FALSE(wheel.Cancel(ids[idx])) << "double cancel index " << idx;
    cancelled[idx] = true;
  }
  EXPECT_EQ(wheel.ActiveCount(), kTimerCount - kCancelCount);

  TimestampMs now = 0;
  std::size_t total_fired = 0;
  while (now < kHorizonMs) {
    const std::uint64_t mode = rng() % 100u;
    TimestampMs step = 0;
    if (mode < 50u) {
      step = 1 + static_cast<TimestampMs>(rng() % 50u);
    } else if (mode < 80u) {
      step = 1 + static_cast<TimestampMs>(rng() % 1'000u);
    } else {
      step = 1 + static_cast<TimestampMs>(rng() % 500'000u);
    }
    if (step > kHorizonMs - now) {
      step = kHorizonMs - now;
    }
    now += step;

    total_fired += wheel.AdvanceTo(now);
    EXPECT_EQ(wheel.CurrentMs(), now);
    EXPECT_EQ(wheel.ActiveCount() + total_fired, kTimerCount - kCancelCount);
  }

  EXPECT_EQ(wheel.CurrentMs(), kHorizonMs);
  EXPECT_EQ(total_fired, kTimerCount - kCancelCount);
  EXPECT_EQ(wheel.ActiveCount(), 0u);

  for (std::size_t i = 0; i < kTimerCount; ++i) {
    if (cancelled[i]) {
      EXPECT_EQ(fire_count[i], 0u) << "cancelled timer " << i;
      continue;
    }
    EXPECT_EQ(fire_count[i], 1u) << "timer " << i;
    EXPECT_EQ(fired_at_ms[i], expected_ms[i]) << "timer " << i;
  }
}

TEST(HierarchicalTimerWheelTest, NegativeTimestampsCrossingZeroFireExactly) {
  HierarchicalTimerWheel wheel(-5'000);
  std::vector<std::pair<TimerId, TimestampMs>> fired;

  const TimerId neg_id = wheel.ScheduleAt(-3'000, [&](TimerId id) {
    fired.emplace_back(id, wheel.CurrentMs());
  });
  const TimerId neg_near_zero = wheel.ScheduleAt(-1, [&](TimerId id) {
    fired.emplace_back(id, wheel.CurrentMs());
  });
  const TimerId zero_id = wheel.ScheduleAt(0, [&](TimerId id) {
    fired.emplace_back(id, wheel.CurrentMs());
  });
  const TimerId cross_id = wheel.ScheduleAfter(10'000, [&](TimerId id) {
    fired.emplace_back(id, wheel.CurrentMs());
  });

  EXPECT_EQ(wheel.AdvanceTo(-4'001), 0u);
  EXPECT_EQ(wheel.AdvanceTo(-3'000), 1u);
  ASSERT_EQ(fired.size(), 1u);
  EXPECT_EQ(fired[0].first, neg_id);
  EXPECT_EQ(fired[0].second, -3'000);

  EXPECT_EQ(wheel.AdvanceTo(-1), 1u);
  ASSERT_EQ(fired.size(), 2u);
  EXPECT_EQ(fired[1].first, neg_near_zero);
  EXPECT_EQ(fired[1].second, -1);

  EXPECT_EQ(wheel.AdvanceTo(0), 1u);
  ASSERT_EQ(fired.size(), 3u);
  EXPECT_EQ(fired[2].first, zero_id);
  EXPECT_EQ(fired[2].second, 0);

  EXPECT_EQ(wheel.AdvanceTo(4'999), 0u);
  EXPECT_EQ(wheel.AdvanceTo(5'000), 1u);
  ASSERT_EQ(fired.size(), 4u);
  EXPECT_EQ(fired[3].first, cross_id);
  EXPECT_EQ(fired[3].second, 5'000);
  EXPECT_EQ(wheel.ActiveCount(), 0u);

  // Negative start with delay 0 fires immediately at the negative current time.
  HierarchicalTimerWheel neg_now(-500);
  TimestampMs neg_fired_at = 1;
  neg_now.ScheduleAfter(0, [&](TimerId) { neg_fired_at = neg_now.CurrentMs(); });
  EXPECT_EQ(neg_now.AdvanceTo(-500), 1u);
  EXPECT_EQ(neg_fired_at, -500);
  EXPECT_EQ(neg_now.ActiveCount(), 0u);
}

TEST(HierarchicalTimerWheelTest, Int64MaxSaturationAndBoundaryScheduleAt) {
  constexpr TimestampMs kMax = std::numeric_limits<TimestampMs>::max();

  {
    HierarchicalTimerWheel wheel(kMax);
    std::vector<TimestampMs> fired_at;
    const TimerId id1 = wheel.ScheduleAfter(100, [&](TimerId) {
      fired_at.push_back(wheel.CurrentMs());
    });
    const TimerId id2 = wheel.ScheduleAfter(kMax, [&](TimerId) {
      fired_at.push_back(wheel.CurrentMs());
    });
    EXPECT_NE(id1, kInvalidTimerId);
    EXPECT_NE(id2, kInvalidTimerId);
    EXPECT_EQ(wheel.ActiveCount(), 2u);
    EXPECT_EQ(wheel.AdvanceTo(kMax), 2u);
    EXPECT_EQ(wheel.ActiveCount(), 0u);
    ASSERT_EQ(fired_at.size(), 2u);
    for (const TimestampMs t : fired_at) {
      EXPECT_EQ(t, kMax);
    }
  }

  {
    constexpr TimestampMs kStart = kMax - 1'000;
    HierarchicalTimerWheel wheel(kStart);
    std::vector<TimestampMs> fired_at;
    const TimerId before_max = wheel.ScheduleAt(kMax - 1, [&](TimerId) {
      fired_at.push_back(wheel.CurrentMs());
    });
    const TimerId at_max = wheel.ScheduleAt(kMax, [&](TimerId) {
      fired_at.push_back(wheel.CurrentMs());
    });
    EXPECT_NE(before_max, kInvalidTimerId);
    EXPECT_NE(at_max, kInvalidTimerId);
    EXPECT_EQ(wheel.ActiveCount(), 2u);
    EXPECT_EQ(wheel.AdvanceTo(kMax - 1), 1u);
    ASSERT_EQ(fired_at.size(), 1u);
    EXPECT_EQ(fired_at[0], kMax - 1);
    EXPECT_EQ(wheel.ActiveCount(), 1u);
    EXPECT_EQ(wheel.AdvanceTo(kMax), 1u);
    ASSERT_EQ(fired_at.size(), 2u);
    EXPECT_EQ(fired_at[1], kMax);
    EXPECT_EQ(wheel.ActiveCount(), 0u);
    EXPECT_EQ(wheel.CurrentMs(), kMax);
  }
}

TEST(HierarchicalTimerWheelTest, ThrowingCallbackDoesNotStrandSameTickTimer) {
  HierarchicalTimerWheel wheel(0);
  std::vector<TimestampMs> fired_at;

  // Direct L0 same-tick timers fire in reverse schedule order, so schedule the
  // non-throwing timer first and the throwing timer second.
  const TimerId t2 = wheel.ScheduleAt(100, [&](TimerId) {
    fired_at.push_back(wheel.CurrentMs());
  });
  const TimerId t1 = wheel.ScheduleAt(100, [&](TimerId) {
    fired_at.push_back(wheel.CurrentMs());
    throw std::runtime_error("boom");
  });
  EXPECT_NE(t1, kInvalidTimerId);
  EXPECT_NE(t2, kInvalidTimerId);
  EXPECT_EQ(wheel.ActiveCount(), 2u);

  EXPECT_THROW(wheel.AdvanceTo(100), std::runtime_error);
  EXPECT_EQ(wheel.ActiveCount(), 1u);
  ASSERT_EQ(fired_at.size(), 1u);
  EXPECT_EQ(fired_at[0], 100);

  // T2 was drained into the due list before T1 ran, so it fires immediately
  // at the same tick on the next AdvanceTo without waiting a full wheel lap.
  EXPECT_EQ(wheel.AdvanceTo(100), 1u);
  EXPECT_EQ(wheel.ActiveCount(), 0u);
  ASSERT_EQ(fired_at.size(), 2u);
  EXPECT_EQ(fired_at[1], 100);
  EXPECT_EQ(wheel.CurrentMs(), 100);
}

TEST(HierarchicalTimerWheelTest, CallbackSchedulesTwoThousandTimers) {
  HierarchicalTimerWheel wheel(0);
  constexpr std::size_t kSpawned = 2'000;
  constexpr TimestampMs kLastExpiry = 10 + 6 * 250 + 499;
  std::vector<TimestampMs> expected(kSpawned, 0);
  std::vector<TimestampMs> fired_at(kSpawned, -1);
  std::vector<std::size_t> counts(kSpawned, 0);

  wheel.ScheduleAfter(10, [&](TimerId) {
    for (std::size_t i = 0; i < kSpawned; ++i) {
      const TimestampMs delay =
          static_cast<TimestampMs>((i % 7) * 250 + (i % 500));
      expected[i] = 10 + delay;
      wheel.ScheduleAfter(delay, [&, i](TimerId) {
        ++counts[i];
        fired_at[i] = wheel.CurrentMs();
      });
    }
  });

  EXPECT_EQ(wheel.ActiveCount(), 1u);
  EXPECT_EQ(wheel.AdvanceTo(kLastExpiry), 1u + kSpawned);
  EXPECT_EQ(wheel.ActiveCount(), 0u);
  for (std::size_t i = 0; i < kSpawned; ++i) {
    EXPECT_EQ(counts[i], 1u) << "timer " << i;
    EXPECT_EQ(fired_at[i], expected[i]) << "timer " << i;
  }
}

}  // namespace
