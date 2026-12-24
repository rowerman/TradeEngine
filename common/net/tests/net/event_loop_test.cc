#include "te/net/event_loop.h"

#include "te/net/base/countdown_latch.h"
#include "te/net/base/current_thread.h"
#include "te/net/channel.h"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <iostream>
#include <sys/socket.h>
#include <thread>
#include <type_traits>
#include <unistd.h>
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

static_assert(!std::is_copy_constructible_v<te::net::EventLoop>);
static_assert(!std::is_copy_assignable_v<te::net::EventLoop>);

struct SocketPair {
  int fds[2] = {-1, -1};

  SocketPair() {
    const int rc = ::socketpair(
        AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, fds);
    CHECK(rc == 0);
  }

  ~SocketPair() {
    if (fds[0] >= 0) {
      ::close(fds[0]);
    }
    if (fds[1] >= 0) {
      ::close(fds[1]);
    }
  }

  SocketPair(const SocketPair&) = delete;
  SocketPair& operator=(const SocketPair&) = delete;

  bool WriteByte(char b) const { return ::write(fds[1], &b, 1) == 1; }
  bool ReadByte(char* out) const { return ::read(fds[0], out, 1) == 1; }
};

void TestThreadLocalLoopAndOwnership() {
  using te::net::EventLoop;

  CHECK(EventLoop::GetEventLoopOfCurrentThread() == nullptr);

  {
    EventLoop loop;
    CHECK(EventLoop::GetEventLoopOfCurrentThread() == &loop);
    CHECK(loop.IsInLoopThread());
    CHECK(!loop.EventHandling());
    CHECK(!loop.CallingPendingFunctors());
    CHECK(loop.Iteration() == 0);
    CHECK(!loop.PollReturnTime().Valid());
    CHECK(loop.QueueSize() == 0);

    bool other_saw_null = false;
    bool other_is_in_loop = true;
    std::thread other([&]() {
      other_saw_null = (EventLoop::GetEventLoopOfCurrentThread() == nullptr);
      other_is_in_loop = loop.IsInLoopThread();
    });
    other.join();

    CHECK(other_saw_null);
    CHECK(!other_is_in_loop);
  }

  CHECK(EventLoop::GetEventLoopOfCurrentThread() == nullptr);
}

void TestRunInLoopSynchronous() {
  using te::net::EventLoop;

  EventLoop loop;
  bool executed = false;
  int tid_inside = 0;

  loop.RunInLoop([&]() {
    executed = true;
    tid_inside = te::net::current_thread::Tid();
  });

  CHECK(executed);
  CHECK(tid_inside == te::net::current_thread::Tid());
  CHECK(loop.QueueSize() == 0);
}

void TestCrossThreadQueueInLoopAndQuit() {
  using te::net::CountDownLatch;
  using te::net::EventLoop;

  EventLoop* loop_ptr = nullptr;
  CountDownLatch ready(1);
  CountDownLatch caller_done(1);
  int loop_tid = 0;
  int ran_tid = 0;
  std::atomic<bool> task_ran{false};
  std::atomic<int64_t> iter_after{0};
  std::atomic<bool> ts_valid{false};
  std::chrono::steady_clock::time_point loop_exit_time;

  std::thread loop_thread([&]() {
    EventLoop loop;
    loop_ptr = &loop;
    loop_tid = te::net::current_thread::Tid();
    ready.CountDown();
    loop.Loop();
    loop_exit_time = std::chrono::steady_clock::now();
    iter_after.store(loop.Iteration(), std::memory_order_release);
    ts_valid.store(loop.PollReturnTime().Valid(), std::memory_order_release);
    caller_done.Wait();
  });

  ready.Wait();
  const auto start = std::chrono::steady_clock::now();

  loop_ptr->QueueInLoop([&]() {
    ran_tid = te::net::current_thread::Tid();
    task_ran.store(true, std::memory_order_release);
    loop_ptr->Quit();
  });
  caller_done.CountDown();

  loop_thread.join();
  const auto elapsed_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(loop_exit_time -
                                                            start)
          .count();

  CHECK(task_ran.load(std::memory_order_acquire));
  CHECK(ran_tid == loop_tid);
  CHECK(iter_after.load(std::memory_order_acquire) >= 1);
  CHECK(ts_valid.load(std::memory_order_acquire));
  // Must wake up via eventfd promptly rather than waiting for 10s poll timeout.
  CHECK(elapsed_ms < 2000);
}

void TestQuitFromOtherThreadUnblocksLoop() {
  using te::net::CountDownLatch;
  using te::net::EventLoop;

  EventLoop* loop_ptr = nullptr;
  CountDownLatch ready(1);
  CountDownLatch caller_done(1);
  std::chrono::steady_clock::time_point loop_exit_time;

  std::thread loop_thread([&]() {
    EventLoop loop;
    loop_ptr = &loop;
    ready.CountDown();
    loop.Loop();
    loop_exit_time = std::chrono::steady_clock::now();
    caller_done.Wait();
  });

  ready.Wait();
  // Give the loop thread a moment to enter Poller::Poll().
  std::this_thread::sleep_for(std::chrono::milliseconds(30));

  const auto start = std::chrono::steady_clock::now();
  loop_ptr->Quit();
  caller_done.CountDown();
  loop_thread.join();
  const auto elapsed_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(loop_exit_time -
                                                            start)
          .count();

  CHECK(elapsed_ms < 2000);
}

void TestQueueInLoopInsidePendingFunctor() {
  using te::net::EventLoop;

  EventLoop loop;
  std::vector<int> order;
  int64_t iter1 = 0;
  int64_t iter2 = 0;
  bool calling_flag_inside = false;

  loop.QueueInLoop([&]() {
    calling_flag_inside = loop.CallingPendingFunctors();
    iter1 = loop.Iteration();
    order.push_back(1);
    loop.QueueInLoop([&]() {
      iter2 = loop.Iteration();
      order.push_back(2);
      loop.Quit();
    });
  });
  CHECK(loop.QueueSize() == 1);

  // Wake up loop so the first functor runs without blocking on Poll().
  loop.Wakeup();
  const auto start = std::chrono::steady_clock::now();
  loop.Loop();
  const auto elapsed_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - start)
          .count();

  CHECK(calling_flag_inside);
  CHECK(order.size() == 2);
  CHECK(order[0] == 1);
  CHECK(order[1] == 2);
  CHECK(iter2 > iter1);
  CHECK(elapsed_ms < 2000);
}

void TestLoopOnceZeroTimeoutAndChannelIO() {
  using te::net::Channel;
  using te::net::EventLoop;
  using te::net::Timestamp;

  EventLoop loop;
  SocketPair sp;
  Channel ch(&loop, sp.fds[0]);

  CHECK(!loop.HasChannel(&ch));
  CHECK(ch.OwnerLoop() == &loop);

  int read_calls = 0;
  char received = '\0';
  bool event_handling_inside = false;
  ch.SetReadCallback([&](Timestamp ts) {
    ++read_calls;
    event_handling_inside = loop.EventHandling();
    CHECK(ts.Valid());
    sp.ReadByte(&received);
  });

  ch.EnableReading();
  CHECK(loop.HasChannel(&ch));

  int functor_calls = 0;
  loop.QueueInLoop([&]() { ++functor_calls; });
  CHECK(loop.QueueSize() == 1);

  // Idle socketpair + queued functor: LoopOnce(0) returns quickly.
  const auto start = std::chrono::steady_clock::now();
  loop.LoopOnce(0);
  const auto elapsed_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - start)
          .count();

  CHECK(elapsed_ms < 500);
  CHECK(loop.Iteration() == 1);
  CHECK(loop.PollReturnTime().Valid());
  CHECK(functor_calls == 1);
  CHECK(loop.QueueSize() == 0);
  CHECK(read_calls == 0);

  // Write byte to socketpair: LoopOnce(0) dispatches Channel read callback.
  CHECK(sp.WriteByte('Z'));
  loop.LoopOnce(0);
  CHECK(loop.Iteration() == 2);
  CHECK(read_calls == 1);
  CHECK(received == 'Z');
  CHECK(event_handling_inside);
  CHECK(!loop.EventHandling());

  ch.DisableAll();
  ch.Remove();
  CHECK(!loop.HasChannel(&ch));
}

void TestConcurrentQueueInLoopAndQuit() {
  using te::net::CountDownLatch;
  using te::net::EventLoop;

  constexpr int kNumProducers = 4;
  constexpr int kTasksPerProducer = 250;
  constexpr int kExpectedTotal = kNumProducers * kTasksPerProducer;

  EventLoop* loop_ptr = nullptr;
  CountDownLatch ready(1);
  CountDownLatch producers_done(1);
  std::atomic<int> counter{0};

  std::thread loop_thread([&]() {
    EventLoop loop;
    loop_ptr = &loop;
    ready.CountDown();
    loop.Loop();
    producers_done.Wait();
  });

  ready.Wait();

  std::vector<std::thread> producers;
  producers.reserve(kNumProducers);
  for (int p = 0; p < kNumProducers; ++p) {
    producers.emplace_back([&]() {
      for (int i = 0; i < kTasksPerProducer; ++i) {
        loop_ptr->QueueInLoop([&]() {
          const int done = counter.fetch_add(1, std::memory_order_acq_rel) + 1;
          if (done == kExpectedTotal) {
            loop_ptr->Quit();
          }
        });
      }
    });
  }

  for (auto& t : producers) {
    t.join();
  }
  producers_done.CountDown();
  loop_thread.join();

  CHECK(counter.load(std::memory_order_acquire) == kExpectedTotal);
}

void TestConcurrentQuitStress() {
  using te::net::CountDownLatch;
  using te::net::EventLoop;

  for (int round = 0; round < 20; ++round) {
    EventLoop* loop_ptr = nullptr;
    CountDownLatch ready(1);
    CountDownLatch quitters_done(1);
    std::thread loop_thread([&]() {
      EventLoop loop;
      loop_ptr = &loop;
      ready.CountDown();
      loop.Loop();
      quitters_done.Wait();
    });

    ready.Wait();
    std::vector<std::thread> quitters;
    quitters.reserve(4);
    for (int q = 0; q < 4; ++q) {
      quitters.emplace_back([&]() {
        loop_ptr->QueueInLoop([]() {});
        loop_ptr->Quit();
      });
    }
    for (auto& t : quitters) {
      t.join();
    }
    quitters_done.CountDown();
    loop_thread.join();
  }
}

void TestQuitBeforeLoopReturnsImmediately() {
  using te::net::EventLoop;

  EventLoop loop;
  loop.Quit();
  const auto start = std::chrono::steady_clock::now();
  loop.Loop();
  const auto elapsed_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - start)
          .count();
  CHECK(elapsed_ms < 500);
  CHECK(loop.Iteration() == 0);
}

void TestIgnoreSigPipe() {
  // EventLoop's translation unit registers IgnoreSigPipe before main().
  SocketPair sp;
  ::close(sp.fds[0]);
  sp.fds[0] = -1;

  const char byte = 'X';
  errno = 0;
  const ssize_t n = ::write(sp.fds[1], &byte, 1);
  CHECK(n == -1);
  CHECK(errno == EPIPE);
}

}  // namespace

int main() {
  TestThreadLocalLoopAndOwnership();
  TestRunInLoopSynchronous();
  TestCrossThreadQueueInLoopAndQuit();
  TestQuitFromOtherThreadUnblocksLoop();
  TestQueueInLoopInsidePendingFunctor();
  TestLoopOnceZeroTimeoutAndChannelIO();
  TestConcurrentQueueInLoopAndQuit();
  TestConcurrentQuitStress();
  TestQuitBeforeLoopReturnsImmediately();
  TestIgnoreSigPipe();

  if (failures != 0) {
    std::cerr << failures << " check(s) failed\n";
    return 1;
  }
  return 0;
}
