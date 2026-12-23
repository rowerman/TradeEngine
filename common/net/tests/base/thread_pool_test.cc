#include "te/net/base/blocking_queue.h"
#include "te/net/base/bounded_blocking_queue.h"
#include "te/net/base/countdown_latch.h"
#include "te/net/base/thread_pool.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <exception>
#include <iostream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#define CHECK(expression) Check((expression), #expression, __LINE__)

namespace {

std::atomic<int> failures{0};
std::mutex error_mutex;

void Check(bool condition, const char* expression, int line) {
  if (!condition) {
    std::lock_guard<std::mutex> lock(error_mutex);
    std::cerr << "line " << line << ": check failed: " << expression << '\n';
    failures.fetch_add(1, std::memory_order_relaxed);
  }
}

template <typename Predicate>
bool WaitUntil(
    Predicate predicate,
    std::chrono::milliseconds timeout = std::chrono::milliseconds(5000)) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (!predicate()) {
    if (std::chrono::steady_clock::now() >= deadline) {
      return predicate();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return true;
}

class MoveOnlyNonDefault {
 public:
  explicit MoveOnlyNonDefault(int value) : value_(value) {}
  MoveOnlyNonDefault() = delete;
  MoveOnlyNonDefault(const MoveOnlyNonDefault&) = delete;
  MoveOnlyNonDefault& operator=(const MoveOnlyNonDefault&) = delete;
  MoveOnlyNonDefault(MoveOnlyNonDefault&&) = default;
  MoveOnlyNonDefault& operator=(MoveOnlyNonDefault&&) = default;
  ~MoveOnlyNonDefault() = default;

  int Value() const noexcept { return value_; }

 private:
  int value_;
};

// Moves retain the shared pointer so queue slot destruction is observable.
class CopyingMoveSharedPtr {
 public:
  explicit CopyingMoveSharedPtr(std::shared_ptr<int> value)
      : value_(std::move(value)) {}
  CopyingMoveSharedPtr(const CopyingMoveSharedPtr&) = default;
  CopyingMoveSharedPtr(CopyingMoveSharedPtr&& other) noexcept
      : value_(other.value_) {}
  CopyingMoveSharedPtr& operator=(const CopyingMoveSharedPtr&) = delete;
  CopyingMoveSharedPtr& operator=(CopyingMoveSharedPtr&&) = delete;

  int Value() const noexcept { return *value_; }

 private:
  std::shared_ptr<int> value_;
};

template <typename Queue>
void StressMoveOnlyQueue(Queue& queue, int producer_count, int consumer_count,
                         int items_per_producer) {
  const int total_items = producer_count * items_per_producer;
  CHECK(total_items % consumer_count == 0);
  const int items_per_consumer = total_items / consumer_count;

  std::vector<std::atomic<int>> seen(static_cast<std::size_t>(total_items));
  for (auto& count : seen) {
    count.store(0, std::memory_order_relaxed);
  }

  te::net::CountDownLatch ready(producer_count + consumer_count);
  te::net::CountDownLatch go(1);
  std::vector<std::thread> threads;
  threads.reserve(static_cast<std::size_t>(producer_count + consumer_count));

  for (int producer = 0; producer < producer_count; ++producer) {
    threads.emplace_back([&, producer]() {
      ready.CountDown();
      go.Wait();
      for (int i = 0; i < items_per_producer; ++i) {
        const int id = producer * items_per_producer + i;
        queue.Put(std::make_unique<int>(id));
      }
    });
  }

  for (int consumer = 0; consumer < consumer_count; ++consumer) {
    threads.emplace_back([&]() {
      ready.CountDown();
      go.Wait();
      for (int i = 0; i < items_per_consumer; ++i) {
        std::unique_ptr<int> item = queue.Take();
        CHECK(item != nullptr);
        if (item != nullptr) {
          const int id = *item;
          CHECK(id >= 0 && id < total_items);
          if (id >= 0 && id < total_items) {
            seen[static_cast<std::size_t>(id)].fetch_add(
                1, std::memory_order_relaxed);
          }
        }
      }
    });
  }

  ready.Wait();
  go.CountDown();
  for (auto& thread : threads) {
    thread.join();
  }

  for (const auto& count : seen) {
    CHECK(count.load(std::memory_order_relaxed) == 1);
  }
  CHECK(queue.Size() == 0);
}

void TestBlockingQueue() {
  using te::net::BlockingQueue;

  BlockingQueue<int> queue;
  queue.Put(1);
  queue.Put(2);
  queue.Put(3);
  CHECK(queue.Size() == 3);

  std::deque<int> drained = queue.Drain();
  CHECK(drained.size() == 3);
  CHECK(drained.front() == 1);
  CHECK(drained[1] == 2);
  CHECK(drained.back() == 3);
  CHECK(queue.Size() == 0);
  CHECK(queue.Drain().empty());

  BlockingQueue<std::unique_ptr<int>> move_queue;
  move_queue.Put(std::make_unique<int>(7));
  std::deque<std::unique_ptr<int>> move_drained = move_queue.Drain();
  CHECK(move_drained.size() == 1);
  CHECK(move_drained.front() != nullptr);
  if (!move_drained.empty() && move_drained.front() != nullptr) {
    CHECK(*move_drained.front() == 7);
  }

  BlockingQueue<std::unique_ptr<int>> stress_queue;
  StressMoveOnlyQueue(stress_queue, 4, 4, 1000);
}

void TestBoundedBlockingQueueBasics() {
  using te::net::BoundedBlockingQueue;

  bool threw = false;
  try {
    BoundedBlockingQueue<int> invalid(0);
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  CHECK(threw);

  BoundedBlockingQueue<int> queue(2);
  CHECK(queue.Capacity() == 2);
  CHECK(queue.Empty());
  CHECK(!queue.Full());
  CHECK(queue.Size() == 0);

  queue.Put(1);
  queue.Put(2);
  CHECK(!queue.Empty());
  CHECK(queue.Full());
  CHECK(queue.Size() == 2);

  std::atomic<bool> producer_started{false};
  std::atomic<bool> producer_finished{false};
  std::thread producer([&]() {
    producer_started.store(true, std::memory_order_release);
    queue.Put(3);
    producer_finished.store(true, std::memory_order_release);
  });

  CHECK(WaitUntil([&]() {
    return producer_started.load(std::memory_order_acquire);
  }));
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  CHECK(!producer_finished.load(std::memory_order_acquire));
  CHECK(queue.Full());
  CHECK(queue.Size() == 2);

  CHECK(queue.Take() == 1);
  CHECK(WaitUntil([&]() {
    return producer_finished.load(std::memory_order_acquire);
  }));
  CHECK(queue.Take() == 2);
  CHECK(queue.Take() == 3);
  producer.join();
  CHECK(queue.Empty());
  CHECK(!queue.Full());
  CHECK(queue.Size() == 0);

  BoundedBlockingQueue<MoveOnlyNonDefault> move_queue(3);
  move_queue.Put(MoveOnlyNonDefault(10));
  move_queue.Put(MoveOnlyNonDefault(20));
  CHECK(move_queue.Take().Value() == 10);
  move_queue.Put(MoveOnlyNonDefault(30));
  move_queue.Put(MoveOnlyNonDefault(40));
  CHECK(move_queue.Full());
  CHECK(move_queue.Take().Value() == 20);
  CHECK(move_queue.Take().Value() == 30);
  CHECK(move_queue.Take().Value() == 40);
  CHECK(move_queue.Empty());
}

void TestBoundedBlockingQueueCapacityOneWraparound() {
  te::net::BoundedBlockingQueue<int> queue(1);
  for (int i = 0; i < 8; ++i) {
    queue.Put(i);
    CHECK(queue.Full());
    CHECK(queue.Take() == i);
    CHECK(queue.Empty());
  }
}

void TestBoundedBlockingQueueTakeReleasesSlot() {
  te::net::BoundedBlockingQueue<CopyingMoveSharedPtr> queue(1);
  auto value = std::make_shared<int>(42);
  std::weak_ptr<int> observed = value;

  queue.Put(CopyingMoveSharedPtr(std::move(value)));
  CHECK(!observed.expired());

  {
    CopyingMoveSharedPtr taken = queue.Take();
    CHECK(taken.Value() == 42);
    CHECK(!observed.expired());
  }
  CHECK(observed.expired());
  CHECK(queue.Empty());
}

void TestBoundedBlockingQueueStress() {
  te::net::BoundedBlockingQueue<std::unique_ptr<int>> queue(17);
  StressMoveOnlyQueue(queue, 4, 4, 1000);
}

void TestThreadPoolStartZero() {
  using te::net::ThreadPool;

  ThreadPool default_pool;
  CHECK(default_pool.Name() == "ThreadPool");

  ThreadPool pool("InlinePool");
  CHECK(pool.Name() == "InlinePool");
  CHECK(pool.QueueSize() == 0);

  std::atomic<int> init_calls{0};
  std::atomic<int> task_calls{0};
  std::atomic<bool> ran_on_calling_thread{false};
  pool.SetThreadInitCallback([&]() {
    init_calls.fetch_add(1, std::memory_order_relaxed);
  });

  const std::thread::id calling_thread = std::this_thread::get_id();
  pool.Start(0);
  CHECK(init_calls.load(std::memory_order_acquire) == 1);

  pool.Run([&]() {
    task_calls.fetch_add(1, std::memory_order_relaxed);
    ran_on_calling_thread.store(
        std::this_thread::get_id() == calling_thread,
        std::memory_order_release);
  });
  CHECK(task_calls.load(std::memory_order_acquire) == 1);
  CHECK(ran_on_calling_thread.load(std::memory_order_acquire));
  CHECK(pool.QueueSize() == 0);

  bool second_start_threw = false;
  try {
    pool.Start(0);
  } catch (const std::logic_error&) {
    second_start_threw = true;
  }
  CHECK(second_start_threw);

  pool.Stop();
  pool.Stop();

  ThreadPool never_started("NeverStarted");
  never_started.Stop();
  never_started.Stop();
}

void TestThreadPoolInvalidThreadCount() {
  te::net::ThreadPool pool("InvalidThreadCountPool");
  bool threw = false;
  try {
    pool.Start(-1);
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  CHECK(threw);

  pool.Start(0);
  pool.Stop();
}

void TestThreadPoolStoppedStateConsistency() {
  {
    te::net::ThreadPool pool("StoppedInlinePool");
    pool.Start(0);
    pool.Stop();

    bool ran = false;
    pool.Run([&]() { ran = true; });
    CHECK(!ran);

    bool start_threw = false;
    try {
      pool.Start(0);
    } catch (const std::logic_error&) {
      start_threw = true;
    }
    CHECK(start_threw);
  }

  {
    te::net::ThreadPool pool("StoppedWorkerPool");
    pool.Start(2);
    pool.Stop();

    std::atomic<bool> ran{false};
    pool.Run([&]() { ran.store(true, std::memory_order_release); });
    CHECK(!ran.load(std::memory_order_acquire));

    bool start_threw = false;
    try {
      pool.Start(2);
    } catch (const std::logic_error&) {
      start_threw = true;
    }
    CHECK(start_threw);
  }
}

void TestThreadPoolDoubleStartWorkers() {
  te::net::ThreadPool pool("DoubleStartPool");
  pool.Start(2);

  bool threw = false;
  try {
    pool.Start(2);
  } catch (const std::logic_error&) {
    threw = true;
  }
  CHECK(threw);
  pool.Stop();
}

void TestThreadPoolStartZeroInitCallbackFailure() {
  te::net::ThreadPool pool("ThrowingInitPool");
  int init_attempts = 0;
  pool.SetThreadInitCallback([&]() {
    ++init_attempts;
    throw std::runtime_error("init failure");
  });

  bool threw = false;
  try {
    pool.Start(0);
  } catch (const std::runtime_error&) {
    threw = true;
  }
  CHECK(threw);
  CHECK(init_attempts == 1);

  pool.SetThreadInitCallback([&]() { ++init_attempts; });
  pool.Start(0);
  CHECK(init_attempts == 2);

  bool ran = false;
  pool.Run([&]() { ran = true; });
  CHECK(ran);
  pool.Stop();
}

void TestThreadPoolMultithreaded() {
  using te::net::ThreadPool;

  constexpr int kThreadCount = 4;
  constexpr int kTaskCount = 4000;
  ThreadPool pool("WorkerPool");
  std::atomic<int> init_calls{0};
  std::atomic<int> completed{0};
  pool.SetThreadInitCallback([&]() {
    init_calls.fetch_add(1, std::memory_order_relaxed);
  });
  pool.Start(kThreadCount);

  for (int i = 0; i < kTaskCount; ++i) {
    pool.Run(
        [&]() { completed.fetch_add(1, std::memory_order_relaxed); });
  }

  pool.Stop();
  pool.Stop();
  CHECK(completed.load(std::memory_order_acquire) == kTaskCount);
  CHECK(init_calls.load(std::memory_order_acquire) == kThreadCount);
}

void TestThreadPoolBoundedShutdown() {
  using te::net::CountDownLatch;
  using te::net::ThreadPool;

  ThreadPool pool("BoundedPool");
  pool.SetMaxQueueSize(1);

  CountDownLatch worker_started(1);
  CountDownLatch release_worker(1);
  std::atomic<int> queued_completed{0};
  std::atomic<int> blocked_completed{0};

  pool.Start(1);
  pool.Run([&]() {
    worker_started.CountDown();
    release_worker.Wait();
  });
  worker_started.Wait();

  pool.Run([&]() {
    queued_completed.fetch_add(1, std::memory_order_release);
  });
  CHECK(WaitUntil([&]() { return pool.QueueSize() == 1; }));

  CountDownLatch producer_started(1);
  std::atomic<bool> producer_returned{false};
  std::thread producer([&]() {
    producer_started.CountDown();
    pool.Run([&]() {
      blocked_completed.fetch_add(1, std::memory_order_release);
    });
    producer_returned.store(true, std::memory_order_release);
  });
  producer_started.Wait();
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  CHECK(!producer_returned.load(std::memory_order_acquire));

  CountDownLatch stopper_started(1);
  std::atomic<bool> stop_returned{false};
  std::thread stopper([&]() {
    stopper_started.CountDown();
    pool.Stop();
    stop_returned.store(true, std::memory_order_release);
  });
  stopper_started.Wait();

  CHECK(WaitUntil([&]() {
    return producer_returned.load(std::memory_order_acquire);
  }));
  CHECK(!stop_returned.load(std::memory_order_acquire));
  CHECK(pool.QueueSize() == 1);

  release_worker.CountDown();
  CHECK(WaitUntil([&]() {
    return stop_returned.load(std::memory_order_acquire);
  }));
  producer.join();
  stopper.join();

  CHECK(queued_completed.load(std::memory_order_acquire) == 1);
  CHECK(blocked_completed.load(std::memory_order_acquire) == 0);
  CHECK(pool.QueueSize() == 0);
  pool.Stop();
}

void TestThreadPoolConcurrentRunAndStop() {
  using te::net::CountDownLatch;
  using te::net::ThreadPool;

  constexpr int kWorkerCount = 2;
  constexpr int kProducerCount = 4;
  ThreadPool pool("ConcurrentStopPool");
  pool.SetMaxQueueSize(1);

  CountDownLatch workers_started(kWorkerCount);
  CountDownLatch release_workers(1);
  std::atomic<int> completed{0};
  std::atomic<int> producers_returned{0};

  pool.Start(kWorkerCount);
  for (int i = 0; i < kWorkerCount; ++i) {
    pool.Run([&]() {
      workers_started.CountDown();
      release_workers.Wait();
    });
  }
  workers_started.Wait();

  CountDownLatch producers_ready(kProducerCount);
  CountDownLatch go(1);
  std::vector<std::thread> producers;
  producers.reserve(kProducerCount);
  for (int i = 0; i < kProducerCount; ++i) {
    producers.emplace_back([&]() {
      producers_ready.CountDown();
      go.Wait();
      pool.Run(
          [&]() { completed.fetch_add(1, std::memory_order_relaxed); });
      producers_returned.fetch_add(1, std::memory_order_release);
    });
  }

  producers_ready.Wait();
  go.CountDown();
  CHECK(WaitUntil([&]() { return pool.QueueSize() == 1; }));

  std::thread stopper([&]() { pool.Stop(); });
  CHECK(WaitUntil([&]() {
    return producers_returned.load(std::memory_order_acquire) ==
           kProducerCount;
  }));

  release_workers.CountDown();
  stopper.join();
  for (auto& producer : producers) {
    producer.join();
  }

  CHECK(completed.load(std::memory_order_acquire) >= 1);
  CHECK(completed.load(std::memory_order_acquire) <= kProducerCount);
  CHECK(pool.QueueSize() == 0);
}

void TestThreadPoolUnboundedQueue() {
  using te::net::CountDownLatch;
  using te::net::ThreadPool;

  ThreadPool pool("UnboundedPool");
  pool.SetMaxQueueSize(1);
  pool.SetMaxQueueSize(0);

  CountDownLatch worker_started(1);
  CountDownLatch release_worker(1);
  std::atomic<int> completed{0};
  pool.Start(1);
  pool.Run([&]() {
    worker_started.CountDown();
    release_worker.Wait();
  });
  worker_started.Wait();

  for (int i = 0; i < 4; ++i) {
    pool.Run(
        [&]() { completed.fetch_add(1, std::memory_order_relaxed); });
  }
  CHECK(pool.QueueSize() == 4);

  release_worker.CountDown();
  pool.Stop();
  CHECK(completed.load(std::memory_order_acquire) == 4);
}

void TestThreadPoolTaskException() {
  using te::net::ThreadPool;

  ThreadPool pool("ExceptionPool");
  std::atomic<bool> threw{false};
  std::atomic<int> completed{0};
  pool.Start(1);
  pool.Run([&]() {
    threw.store(true, std::memory_order_release);
    throw std::runtime_error("task failure");
  });
  pool.Run(
      [&]() { completed.fetch_add(1, std::memory_order_release); });
  pool.Stop();

  CHECK(threw.load(std::memory_order_acquire));
  CHECK(completed.load(std::memory_order_acquire) == 1);
}

void TestThreadPoolDestructorDrains() {
  using te::net::ThreadPool;

  std::atomic<int> completed{0};
  {
    ThreadPool pool("DestructorPool");
    pool.Start(2);
    for (int i = 0; i < 100; ++i) {
      pool.Run(
          [&]() { completed.fetch_add(1, std::memory_order_relaxed); });
    }
  }
  CHECK(completed.load(std::memory_order_acquire) == 100);
}

}  // namespace

int main() {
  TestBlockingQueue();
  TestBoundedBlockingQueueBasics();
  TestBoundedBlockingQueueCapacityOneWraparound();
  TestBoundedBlockingQueueTakeReleasesSlot();
  TestBoundedBlockingQueueStress();
  TestThreadPoolStartZero();
  TestThreadPoolInvalidThreadCount();
  TestThreadPoolStoppedStateConsistency();
  TestThreadPoolDoubleStartWorkers();
  TestThreadPoolStartZeroInitCallbackFailure();
  TestThreadPoolMultithreaded();
  TestThreadPoolConcurrentRunAndStop();
  TestThreadPoolBoundedShutdown();
  TestThreadPoolUnboundedQueue();
  TestThreadPoolTaskException();
  TestThreadPoolDestructorDrains();

  if (failures.load(std::memory_order_acquire) != 0) {
    std::cerr << failures.load(std::memory_order_acquire)
              << " check(s) failed\n";
    return 1;
  }
  return 0;
}
