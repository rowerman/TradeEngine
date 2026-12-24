#include "te/net/timer_queue.h"

#include "te/net/base/countdown_latch.h"
#include "te/net/base/thread.h"
#include "te/net/base/timestamp.h"
#include "te/net/event_loop.h"
#include "te/net/timer.h"
#include "te/net/timer_id.h"

#include <atomic>
#include <chrono>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <vector>

namespace {

int failures = 0;

void Check(bool condition, const char* expression, int line) {
  if (!condition) {
    std::cerr << "line " << line << ": check failed: " << expression << '\n';
    ++failures;
  }
}

#define CHECK(expression) Check((expression), #expression, __LINE__)

static_assert(std::is_copy_constructible_v<te::net::TimerId>);
static_assert(std::is_copy_assignable_v<te::net::TimerId>);
static_assert(!std::is_copy_constructible_v<te::net::Timer>);
static_assert(!std::is_copy_assignable_v<te::net::Timer>);
static_assert(!std::is_copy_constructible_v<te::net::TimerQueue>);
static_assert(!std::is_copy_assignable_v<te::net::TimerQueue>);

void TestSingleShotRunAfter() {
  using te::net::EventLoop;
  using te::net::Timer;
  using te::net::TimerId;

  EventLoop loop;
  int fired = 0;
  const int64_t created_before = Timer::NumCreated();
  const auto start = std::chrono::steady_clock::now();
  std::chrono::steady_clock::time_point fired_at;

  const TimerId id = loop.RunAfter(0.05, [&]() {
    ++fired;
    fired_at = std::chrono::steady_clock::now();
    loop.Quit();
  });

  CHECK(id.Valid());
  CHECK(Timer::NumCreated() == created_before + 1);

  loop.Loop();

  const auto elapsed_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(fired_at - start)
          .count();
  CHECK(fired == 1);
  CHECK(elapsed_ms >= 35);
  CHECK(elapsed_ms < 2000);
}

void TestSameExpirationMultipleTimers() {
  using te::net::EventLoop;
  using te::net::TimerQueue;

  EventLoop loop;
  TimerQueue queue(&loop);
  constexpr int kCount = 10;
  std::vector<int> counts(kCount, 0);
  int total_fired = 0;

  const auto when =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(30);

  for (int i = 0; i < kCount; ++i) {
    queue.AddTimer(
        [&, i]() {
          ++counts[i];
          ++total_fired;
          if (total_fired == kCount) {
            loop.Quit();
          }
        },
        when, 0.0);
  }

  loop.RunAfter(2.0, [&]() { loop.Quit(); });
  loop.Loop();

  CHECK(total_fired == kCount);
  for (int i = 0; i < kCount; ++i) {
    CHECK(counts[i] == 1);
  }
}

void TestPeriodicRunEveryAndCancel() {
  using te::net::EventLoop;
  using te::net::TimerId;

  EventLoop loop;
  constexpr int kTargetCount = 4;
  int count = 0;
  TimerId periodic_id;
  const auto start = std::chrono::steady_clock::now();
  std::chrono::steady_clock::time_point last_fire;

  periodic_id = loop.RunEvery(0.03, [&]() {
    ++count;
    last_fire = std::chrono::steady_clock::now();
    if (count == kTargetCount) {
      loop.Cancel(periodic_id);
      loop.RunAfter(0.08, [&]() { loop.Quit(); });
    }
  });

  CHECK(periodic_id.Valid());
  loop.Loop();

  const auto elapsed_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(last_fire - start)
          .count();
  CHECK(count == kTargetCount);
  CHECK(elapsed_ms >= 90);
  CHECK(elapsed_ms < 2000);
}

void TestRunAtWallClock() {
  using te::net::AddTime;
  using te::net::EventLoop;
  using te::net::Timestamp;

  EventLoop loop;
  int fired = 0;
  const auto start = std::chrono::steady_clock::now();
  std::chrono::steady_clock::time_point fired_at;

  const Timestamp when = AddTime(Timestamp::Now(), 0.04);
  loop.RunAt(when, [&]() {
    ++fired;
    fired_at = std::chrono::steady_clock::now();
    loop.Quit();
  });

  loop.RunAfter(2.0, [&]() { loop.Quit(); });
  loop.Loop();

  const auto elapsed_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(fired_at - start)
          .count();
  CHECK(fired == 1);
  CHECK(elapsed_ms >= 25);
  CHECK(elapsed_ms < 2000);
}

void TestCrossThreadRunAfterAndCancel() {
  using te::net::CountDownLatch;
  using te::net::EventLoop;
  using te::net::Thread;
  using te::net::TimerId;

  EventLoop* loop_ptr = nullptr;
  CountDownLatch ready(1);
  CountDownLatch caller_done(1);
  std::atomic<int> fired_keep{0};
  std::atomic<int> fired_canceled{0};

  Thread loop_thread(
      [&]() {
        EventLoop loop;
        loop_ptr = &loop;
        ready.CountDown();
        loop.Loop();
        caller_done.Wait();
      },
      "timer-loop");
  loop_thread.Start();
  ready.Wait();

  const TimerId keep_id = loop_ptr->RunAfter(0.05, [&]() {
    fired_keep.fetch_add(1, std::memory_order_acq_rel);
  });
  const TimerId cancel_id = loop_ptr->RunAfter(0.06, [&]() {
    fired_canceled.fetch_add(1, std::memory_order_acq_rel);
  });

  CHECK(keep_id.Valid());
  CHECK(cancel_id.Valid());

  // Cancel from another thread before expiration.
  std::thread canceler([&]() { loop_ptr->Cancel(cancel_id); });
  canceler.join();

  loop_ptr->RunAfter(0.12, [&]() { loop_ptr->Quit(); });
  caller_done.CountDown();
  loop_thread.Join();

  CHECK(fired_keep.load(std::memory_order_acquire) == 1);
  CHECK(fired_canceled.load(std::memory_order_acquire) == 0);
}

void TestSelfCancelPeriodicTimer() {
  using te::net::EventLoop;
  using te::net::TimerId;

  EventLoop loop;
  int fired = 0;
  TimerId id;

  id = loop.RunEvery(0.02, [&]() {
    ++fired;
    loop.Cancel(id);
  });

  loop.RunAfter(0.10, [&]() { loop.Quit(); });
  loop.Loop();

  CHECK(fired == 1);
}

void TestCrossCancelSameTickAndPeriodic() {
  using te::net::EventLoop;
  using te::net::TimerId;
  using te::net::TimerQueue;

  // Part 1: Two single-shot timers expiring at the exact same tick mutually
  // cancel each other -> whichever fires first suppresses the other.
  {
    EventLoop loop;
    TimerQueue queue(&loop);
    int fired_a = 0;
    int fired_b = 0;
    TimerId id_a;
    TimerId id_b;

    const auto when =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(30);

    id_a = queue.AddTimer(
        [&]() {
          ++fired_a;
          queue.Cancel(id_b);
        },
        when, 0.0);
    id_b = queue.AddTimer(
        [&]() {
          ++fired_b;
          queue.Cancel(id_a);
        },
        when, 0.0);

    loop.RunAfter(0.10, [&]() { loop.Quit(); });
    loop.Loop();

    CHECK(fired_a + fired_b == 1);
  }

  // Part 2: Timer A cancels periodic timer B (expiring at the same tick).
  {
    EventLoop loop;
    TimerQueue queue(&loop);
    int fired_a = 0;
    int fired_b = 0;
    TimerId id_b;

    const auto when =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(30);

    queue.AddTimer(
        [&]() {
          ++fired_a;
          queue.Cancel(id_b);
        },
        when, 0.0);
    id_b = queue.AddTimer([&]() { ++fired_b; }, when, 0.02);

    loop.RunAfter(0.12, [&]() { loop.Quit(); });
    loop.Loop();

    CHECK(fired_a == 1);
    // B either never fired (A ran first) or fired once and was not restarted.
    CHECK(fired_b <= 1);
  }
}

void TestCancelInvalidAndAlreadyFired() {
  using te::net::EventLoop;
  using te::net::TimerId;

  EventLoop loop;
  TimerId default_id;
  CHECK(!default_id.Valid());
  loop.Cancel(default_id);

  int fired = 0;
  const TimerId id = loop.RunAfter(0.01, [&]() { ++fired; });
  loop.RunAfter(0.04, [&]() {
    // Cancel after timer already fired.
    loop.Cancel(id);
    loop.Cancel(TimerId{});
    loop.Quit();
  });

  loop.Loop();
  CHECK(fired == 1);
}

void TestUnfiredTimersDestroyedCleanlyOnLoopExit() {
  using te::net::EventLoop;

  int fired = 0;
  {
    EventLoop loop;
    loop.RunAfter(60.0, [&]() { ++fired; });
    loop.RunEvery(10.0, [&]() { ++fired; });
    loop.RunAfter(0.01, [&]() { loop.Quit(); });
    loop.Loop();
  }
  CHECK(fired == 0);
}

void TestQueuedAddTimerNeverExecutedNoLeak() {
  using te::net::EventLoop;
  using te::net::TimerId;

  std::atomic<int> fired{0};
  {
    EventLoop loop;
    TimerId id;
    std::thread adder([&]() {
      id = loop.RunAfter(0.5, [&]() {
        fired.fetch_add(1, std::memory_order_acq_rel);
      });
    });
    adder.join();
    CHECK(id.Valid());
    CHECK(loop.QueueSize() == 1);
    // EventLoop exits without ever running Loop()/DoPendingFunctors().
  }
  CHECK(fired.load(std::memory_order_acquire) == 0);
}

void TestPastDelayClampedAndFiresPromptly() {
  using te::net::EventLoop;

  EventLoop loop;
  int fired = 0;
  const auto start = std::chrono::steady_clock::now();

  loop.RunAfter(-5.0, [&]() {
    ++fired;
    loop.Quit();
  });
  loop.Loop();

  const auto elapsed_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - start)
          .count();
  CHECK(fired == 1);
  CHECK(elapsed_ms < 500);
}

void TestExtremeDelaysNoUB() {
  using te::net::EventLoop;
  using te::net::TimerId;

  EventLoop loop;
  int nan_fired = 0;
  int inf_fired = 0;
  int huge_fired = 0;

  const TimerId nan_id = loop.RunAfter(
      std::numeric_limits<double>::quiet_NaN(), [&]() { ++nan_fired; });
  const TimerId inf_id = loop.RunAfter(
      std::numeric_limits<double>::infinity(), [&]() { ++inf_fired; });
  const TimerId huge_id = loop.RunAfter(1e20, [&]() { ++huge_fired; });

  CHECK(nan_id.Valid());
  CHECK(inf_id.Valid());
  CHECK(huge_id.Valid());

  loop.RunAfter(0.03, [&]() {
    loop.Cancel(inf_id);
    loop.Cancel(huge_id);
    loop.Quit();
  });

  const auto start = std::chrono::steady_clock::now();
  loop.Loop();
  const auto elapsed_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - start)
          .count();

  CHECK(nan_fired == 1);
  CHECK(inf_fired == 0);
  CHECK(huge_fired == 0);
  CHECK(elapsed_ms < 1000);
}

void TestTimePointMinFiresImmediatelyNoUB() {
  using te::net::EventLoop;
  using te::net::Timer;
  using te::net::TimerQueue;

  EventLoop loop;
  TimerQueue queue(&loop);
  int fired = 0;

  queue.AddTimer(
      [&]() {
        ++fired;
        loop.Quit();
      },
      Timer::TimePoint::min(), 0.0);

  const auto start = std::chrono::steady_clock::now();
  loop.Loop();
  const auto elapsed_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - start)
          .count();

  CHECK(fired == 1);
  CHECK(elapsed_ms < 500);
}

void TestExceptionInCallbackResetsAndRearms() {
  using te::net::EventLoop;
  using te::net::TimerId;

  EventLoop loop;
  int caught = 0;
  int second_fired = 0;
  int periodic_fired = 0;
  TimerId periodic_id;

  const auto now = std::chrono::steady_clock::now();
  const auto deadline = now + std::chrono::seconds(2);

  loop.RunAfter(0.01, [&]() { throw std::runtime_error("timer boom"); });
  periodic_id = loop.RunEvery(0.02, [&]() {
    ++periodic_fired;
    if (periodic_fired >= 2) {
      loop.Cancel(periodic_id);
    }
  });
  loop.RunAfter(0.05, [&]() { ++second_fired; });

  while ((second_fired == 0 || periodic_fired < 2) &&
         std::chrono::steady_clock::now() < deadline) {
    try {
      loop.LoopOnce(100);
    } catch (const std::runtime_error&) {
      ++caught;
    }
  }

  CHECK(caught == 1);
  CHECK(second_fired == 1);
  CHECK(periodic_fired == 2);
}

}  // namespace

int main() {
  TestSingleShotRunAfter();
  TestSameExpirationMultipleTimers();
  TestPeriodicRunEveryAndCancel();
  TestRunAtWallClock();
  TestCrossThreadRunAfterAndCancel();
  TestSelfCancelPeriodicTimer();
  TestCrossCancelSameTickAndPeriodic();
  TestCancelInvalidAndAlreadyFired();
  TestUnfiredTimersDestroyedCleanlyOnLoopExit();
  TestQueuedAddTimerNeverExecutedNoLeak();
  TestPastDelayClampedAndFiresPromptly();
  TestExtremeDelaysNoUB();
  TestTimePointMinFiresImmediatelyNoUB();
  TestExceptionInCallbackResetsAndRearms();

  if (failures != 0) {
    std::cerr << failures << " check(s) failed\n";
    return 1;
  }
  return 0;
}
