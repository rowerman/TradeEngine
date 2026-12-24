#include "te/net/event_loop_thread.h"
#include "te/net/event_loop_thread_pool.h"

#include "te/net/base/countdown_latch.h"
#include "te/net/base/current_thread.h"
#include "te/net/event_loop.h"

#include <atomic>
#include <chrono>
#include <iostream>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <type_traits>
#include <vector>

namespace {

std::atomic<int> failures{0};

void Check(bool condition, const char* expression, int line) {
  if (!condition) {
    std::cerr << "line " << line << ": check failed: " << expression << '\n';
    failures.fetch_add(1, std::memory_order_relaxed);
  }
}

#define CHECK(expression) Check((expression), #expression, __LINE__)

static_assert(!std::is_copy_constructible_v<te::net::EventLoopThread>);
static_assert(!std::is_copy_assignable_v<te::net::EventLoopThread>);
static_assert(!std::is_copy_constructible_v<te::net::EventLoopThreadPool>);
static_assert(!std::is_copy_assignable_v<te::net::EventLoopThreadPool>);

void TestEventLoopThreadNeverStarted() {
  te::net::EventLoopThread loop_thread(nullptr, "never_started");
}

void TestEventLoopThreadBasicLifecycle() {
  using te::net::CountDownLatch;
  using te::net::EventLoop;
  using te::net::EventLoopThread;

  const int main_tid = te::net::current_thread::Tid();
  std::atomic<int> init_tid{0};
  std::atomic<bool> init_in_loop{false};
  std::atomic<bool> task_ran{false};
  std::atomic<int> task_tid{0};
  std::atomic<bool> task_in_loop{false};
  EventLoop* init_loop = nullptr;
  CountDownLatch task_done(1);

  {
    EventLoopThread loop_thread(
        [&](EventLoop* loop) {
          init_loop = loop;
          init_tid.store(te::net::current_thread::Tid(),
                         std::memory_order_release);
          init_in_loop.store(loop->IsInLoopThread(), std::memory_order_release);
        },
        "worker_basic");

    EventLoop* loop = loop_thread.StartLoop();
    CHECK(loop != nullptr);
    CHECK(loop == init_loop);
    CHECK(!loop->IsInLoopThread());
    CHECK(init_in_loop.load(std::memory_order_acquire));
    CHECK(init_tid.load(std::memory_order_acquire) != main_tid);

    loop->RunInLoop([&]() {
      task_tid.store(te::net::current_thread::Tid(), std::memory_order_release);
      task_in_loop.store(loop->IsInLoopThread(), std::memory_order_release);
      task_ran.store(true, std::memory_order_release);
      task_done.CountDown();
    });

    task_done.Wait();
    CHECK(task_ran.load(std::memory_order_acquire));
    CHECK(task_in_loop.load(std::memory_order_acquire));
    CHECK(task_tid.load(std::memory_order_acquire) ==
          init_tid.load(std::memory_order_acquire));
  }
}

void TestEventLoopThreadQuitAndDestroyStress() {
  using te::net::EventLoop;
  using te::net::EventLoopThread;

  constexpr int kIterations = 80;
  std::atomic<int> completed{0};

  for (int i = 0; i < kIterations; ++i) {
    EventLoopThread loop_thread(
        [&](EventLoop* loop) {
          CHECK(loop != nullptr);
          CHECK(loop->IsInLoopThread());
        },
        "stress");
    EventLoop* loop = loop_thread.StartLoop();
    CHECK(loop != nullptr);

    if (i % 3 == 0) {
      // External thread calls Quit() before ~EventLoopThread() runs.
      std::thread quitter([loop]() { loop->Quit(); });
      quitter.join();
      completed.fetch_add(1, std::memory_order_relaxed);
    } else if (i % 3 == 1) {
      // Queue a self-quit right before destructor runs concurrently.
      loop->QueueInLoop([loop]() { loop->Quit(); });
      completed.fetch_add(1, std::memory_order_relaxed);
    } else {
      // Pure destructor-driven shutdown while loop is idle in Poll().
      completed.fetch_add(1, std::memory_order_relaxed);
    }
  }

  // Stress init callback calling Quit() immediately before loop.Loop() starts.
  for (int i = 0; i < 20; ++i) {
    EventLoopThread loop_thread([](EventLoop* loop) { loop->Quit(); },
                                "init_quit");
    // May return non-null (still exiting) or nullptr (already exited); must
    // neither hang nor return a dangling pointer.
    (void)loop_thread.StartLoop();
  }

  // Also test genuine concurrent external Quit() race where loop.Quit() runs
  // from within the loop thread via QueueInLoop/RunAfter-free callback right
  // as ~EventLoopThread() executes on the main thread.
  for (int i = 0; i < kIterations; ++i) {
    EventLoopThread loop_thread(nullptr, "race_quit");
    EventLoop* loop = loop_thread.StartLoop();
    CHECK(loop != nullptr);
    loop->QueueInLoop([loop]() { loop->Quit(); });
    // Immediately fall out of scope into ~EventLoopThread().
  }

  CHECK(completed.load(std::memory_order_relaxed) == kIterations);
}

void TestPoolZeroThreadsDegradesToBaseLoop() {
  using te::net::EventLoop;
  using te::net::EventLoopThreadPool;

  EventLoop base_loop;
  EventLoopThreadPool pool(&base_loop, "zero_pool");
  CHECK(!pool.Started());
  CHECK(pool.Name() == "zero_pool");

  pool.SetThreadNum(0);

  int init_calls = 0;
  EventLoop* init_loop = nullptr;
  pool.Start([&](EventLoop* loop) {
    ++init_calls;
    init_loop = loop;
  });

  CHECK(pool.Started());
  CHECK(init_calls == 1);
  CHECK(init_loop == &base_loop);

  const std::vector<EventLoop*> all = pool.GetAllLoops();
  CHECK(all.size() == 1);
  CHECK(all[0] == &base_loop);

  for (size_t i = 0; i < 10; ++i) {
    CHECK(pool.GetNextLoop() == &base_loop);
    CHECK(pool.GetLoopForHash(i * 17 + 3) == &base_loop);
  }
}

void TestPoolNegativeThreadsClampedToZero() {
  using te::net::EventLoop;
  using te::net::EventLoopThreadPool;

  EventLoop base_loop;
  EventLoopThreadPool pool(&base_loop, "neg_pool");
  pool.SetThreadNum(-5);

  int init_calls = 0;
  pool.Start([&](EventLoop* loop) {
    CHECK(loop == &base_loop);
    ++init_calls;
  });

  CHECK(init_calls == 1);
  CHECK(pool.GetAllLoops().size() == 1);
  CHECK(pool.GetNextLoop() == &base_loop);
}

void TestPoolMultipleThreadsRoundRobinAndHash() {
  using te::net::CountDownLatch;
  using te::net::EventLoop;
  using te::net::EventLoopThreadPool;

  constexpr int kThreads = 3;
  const int main_tid = te::net::current_thread::Tid();
  EventLoop base_loop;
  std::mutex mu;
  std::set<int> init_tids;
  std::set<EventLoop*> init_loops;
  int init_calls = 0;

  {
    EventLoopThreadPool pool(&base_loop, "multi_pool");
    pool.SetThreadNum(kThreads);
    pool.Start([&](EventLoop* loop) {
      CHECK(loop != nullptr);
      CHECK(loop != &base_loop);
      CHECK(loop->IsInLoopThread());
      const int tid = te::net::current_thread::Tid();
      CHECK(tid != main_tid);
      std::lock_guard<std::mutex> lock(mu);
      ++init_calls;
      init_tids.insert(tid);
      init_loops.insert(loop);
    });

    CHECK(pool.Started());
    CHECK(pool.Name() == "multi_pool");
    {
      std::lock_guard<std::mutex> lock(mu);
      CHECK(init_calls == kThreads);
      CHECK(init_tids.size() == kThreads);
      CHECK(init_loops.size() == kThreads);
    }

    const std::vector<EventLoop*> all = pool.GetAllLoops();
    CHECK(all.size() == kThreads);

    std::map<EventLoop*, int> rr_counts;
    constexpr int kRounds = 10;
    for (int i = 0; i < kThreads * kRounds; ++i) {
      EventLoop* loop = pool.GetNextLoop();
      CHECK(loop == all[static_cast<size_t>(i % kThreads)]);
      ++rr_counts[loop];
    }
    for (EventLoop* loop : all) {
      CHECK(rr_counts[loop] == kRounds);
    }

    // Hash routing is deterministic and matches index modulo loop count.
    for (size_t h = 0; h < 20; ++h) {
      EventLoop* first = pool.GetLoopForHash(h);
      EventLoop* second = pool.GetLoopForHash(h);
      CHECK(first == second);
      CHECK(first == all[h % all.size()]);
    }

    // Queued work executes on every worker loop.
    CountDownLatch work_done(kThreads);
    std::set<int> worker_tids;
    for (EventLoop* loop : all) {
      loop->QueueInLoop([&, loop]() {
        CHECK(loop->IsInLoopThread());
        {
          std::lock_guard<std::mutex> lock(mu);
          worker_tids.insert(te::net::current_thread::Tid());
        }
        work_done.CountDown();
      });
    }
    work_done.Wait();
    {
      std::lock_guard<std::mutex> lock(mu);
      CHECK(worker_tids.size() == kThreads);
      CHECK(worker_tids == init_tids);
    }
  }
}

void TestEventLoopThreadQueueIfRunning() {
  using te::net::CountDownLatch;
  using te::net::EventLoop;
  using te::net::EventLoopThread;

  EventLoopThread loop_thread(nullptr, "queue_if_running");
  std::atomic<int> ran{0};
  CHECK(!loop_thread.QueueIfRunning([&]() { ran.fetch_add(1); }));
  CHECK(ran.load() == 0);

  EventLoop* loop = loop_thread.StartLoop();
  CHECK(loop != nullptr);

  CountDownLatch done(1);
  CHECK(loop_thread.QueueIfRunning([&]() {
    ran.fetch_add(1);
    done.CountDown();
  }));
  done.Wait();
  CHECK(ran.load() == 1);

  // After the worker loop exits via Quit(), QueueIfRunning eventually returns
  // false and never hangs or crashes.
  loop->Quit();
  // Drain by posting a harmless task or waiting briefly for exit.
  for (int i = 0; i < 100; ++i) {
    if (!loop_thread.QueueIfRunning([]() {})) {
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
}

void TestPoolDrainWorkers() {
  using te::net::EventLoop;
  using te::net::EventLoopThreadPool;

  EventLoop base_loop;
  EventLoopThreadPool pool(&base_loop, "drain_pool");
  pool.SetThreadNum(3);
  pool.Start();

  std::atomic<int> counter{0};
  const auto loops = pool.GetAllLoops();
  for (EventLoop* loop : loops) {
    CHECK(pool.QueueOnWorkerIfRunning(loop, [&]() {
      counter.fetch_add(1, std::memory_order_relaxed);
    }));
  }
  CHECK(!pool.QueueOnWorkerIfRunning(&base_loop, []() {}));
  CHECK(!pool.QueueOnWorkerIfRunning(nullptr, []() {}));

  pool.DrainWorkers();
  CHECK(counter.load(std::memory_order_relaxed) == 3);

  // Calling DrainWorkers() after one worker exits externally must not hang.
  loops[0]->Quit();
  std::this_thread::sleep_for(std::chrono::milliseconds(5));
  pool.DrainWorkers();
}

}  // namespace

int main() {
  TestEventLoopThreadNeverStarted();
  TestEventLoopThreadBasicLifecycle();
  TestEventLoopThreadQuitAndDestroyStress();
  TestEventLoopThreadQueueIfRunning();
  TestPoolZeroThreadsDegradesToBaseLoop();
  TestPoolNegativeThreadsClampedToZero();
  TestPoolMultipleThreadsRoundRobinAndHash();
  TestPoolDrainWorkers();

  if (failures.load(std::memory_order_relaxed) != 0) {
    std::cerr << failures.load(std::memory_order_relaxed)
              << " check(s) failed\n";
    return 1;
  }
  return 0;
}
