#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "te/net/base/countdown_latch.h"
#include "te/net/base/current_thread.h"
#include "te/net/base/thread.h"

#include <pthread.h>
#include <sys/types.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

#define CHECK(expression) Check((expression), #expression, __LINE__)

namespace {

int failures = 0;

void Check(bool condition, const char* expression, int line) {
  if (!condition) {
    std::cerr << "line " << line << ": check failed: " << expression << '\n';
    ++failures;
  }
}

bool ExpectStringEqual(const std::string& actual, const std::string& expected,
                       const char* label) {
  if (actual == expected) {
    return true;
  }
  std::cerr << label << ": expected \"" << expected << "\", got \"" << actual
            << "\"\n";
  return false;
}

template <typename T>
bool WaitUntil(const std::atomic<T>& value, T expected) {
  constexpr int kMaxAttempts = 5000;
  for (int attempt = 0; attempt < kMaxAttempts; ++attempt) {
    if (value.load(std::memory_order_acquire) == expected) {
      return true;
    }
    te::net::current_thread::SleepUsec(1000);
  }
  return value.load(std::memory_order_acquire) == expected;
}

void TestCurrentThread() {
  using namespace te::net::current_thread;

  const int main_tid = Tid();
  CHECK(main_tid > 0);
  CHECK(t_cached_tid == main_tid);
  CHECK(ExpectStringEqual(TidString(), std::to_string(main_tid),
                          "CurrentThread::TidString"));
  CHECK(TidStringLength() == static_cast<int>(std::strlen(TidString())));
  CHECK(t_tid_string_length == TidStringLength());
  CHECK(IsMainThread());
  CHECK(static_cast<pid_t>(main_tid) == ::getpid());

  SetName("main-thread-test");
  CHECK(ExpectStringEqual(Name(), "main-thread-test", "CurrentThread::Name"));
  CHECK(ExpectStringEqual(t_thread_name, "main-thread-test",
                          "CurrentThread::t_thread_name"));
  SetName(nullptr);
  CHECK(ExpectStringEqual(Name(), "", "CurrentThread::SetName(nullptr)"));
}

void TestCountDownLatch() {
  using te::net::CountDownLatch;

  CountDownLatch latch(3);
  CHECK(latch.GetCount() == 3);
  latch.CountDown();
  CHECK(latch.GetCount() == 2);
  latch.CountDown();
  CHECK(latch.GetCount() == 1);
  latch.CountDown();
  CHECK(latch.GetCount() == 0);
  latch.CountDown();
  CHECK(latch.GetCount() == 0);

  constexpr int kWaiters = 4;
  CountDownLatch gate(3);
  std::atomic<int> entered{0};
  std::atomic<int> awakened{0};
  std::vector<std::thread> waiters;
  waiters.reserve(kWaiters);
  for (int i = 0; i < kWaiters; ++i) {
    waiters.emplace_back([&]() {
      entered.fetch_add(1, std::memory_order_release);
      gate.Wait();
      awakened.fetch_add(1, std::memory_order_release);
    });
  }

  CHECK(WaitUntil(entered, kWaiters));
  te::net::current_thread::SleepUsec(20 * 1000);
  CHECK(awakened.load(std::memory_order_acquire) == 0);

  gate.CountDown();
  gate.CountDown();
  CHECK(gate.GetCount() == 1);
  CHECK(awakened.load(std::memory_order_acquire) == 0);

  gate.CountDown();
  CHECK(gate.GetCount() == 0);
  CHECK(WaitUntil(awakened, kWaiters));
  gate.CountDown();
  CHECK(gate.GetCount() == 0);

  for (auto& waiter : waiters) {
    waiter.join();
  }
}

void TestThreadNamingAndJoin() {
  using te::net::Thread;

  const int before = Thread::NumCreated();
  {
    Thread default_thread([]() {});
    CHECK(ExpectStringEqual(default_thread.Name(),
                            "Thread" + std::to_string(before + 1),
                            "Thread default name"));
    CHECK(Thread::NumCreated() == before + 1);
    CHECK(!default_thread.Started());
    CHECK(default_thread.Tid() == 0);

    default_thread.Start();
    CHECK(default_thread.Started());
    default_thread.Join();
    default_thread.Join();
    CHECK(Thread::NumCreated() == before + 1);
  }

  const std::string long_name =
      "custom-thread-name-longer-than-fifteen-characters";
  te::net::CountDownLatch recorded(1);
  te::net::CountDownLatch release(1);
  std::string observed_current_name;
  std::string observed_os_name;
  std::atomic<bool> worker_is_main{true};
  {
    Thread thread(
        [&]() {
          observed_current_name = te::net::current_thread::Name();
          worker_is_main.store(te::net::current_thread::IsMainThread(),
                               std::memory_order_release);
          char thread_name[16] = {};
          (void)::pthread_getname_np(::pthread_self(), thread_name,
                                     sizeof(thread_name));
          observed_os_name = thread_name;
          recorded.CountDown();
          release.Wait();
        },
        long_name);

    CHECK(ExpectStringEqual(thread.Name(), long_name, "Thread custom name"));
    thread.Start();
    CHECK(thread.Tid() > 0);
    CHECK(thread.Started());
    recorded.Wait();
    CHECK(!worker_is_main.load(std::memory_order_acquire));
    CHECK(ExpectStringEqual(observed_current_name, long_name,
                            "worker CurrentThread::Name"));
    CHECK(ExpectStringEqual(observed_os_name, long_name.substr(0, 15),
                            "worker OS thread name"));
    release.CountDown();
    thread.Join();
  }
}

void TestConcurrentThreads() {
  using te::net::CountDownLatch;
  using te::net::Thread;

  constexpr int kWorkerCount = 8;
  const int created_before = Thread::NumCreated();
  std::array<std::atomic<pid_t>, kWorkerCount> worker_tids;
  for (auto& tid : worker_tids) {
    tid.store(0, std::memory_order_relaxed);
  }

  std::array<std::string, kWorkerCount> worker_names;
  std::vector<std::unique_ptr<Thread>> threads;
  threads.reserve(kWorkerCount);
  CountDownLatch recorded(kWorkerCount);
  CountDownLatch release(kWorkerCount);

  for (int i = 0; i < kWorkerCount; ++i) {
    auto thread = std::make_unique<Thread>([&, i]() {
      worker_tids[i].store(
          static_cast<pid_t>(te::net::current_thread::Tid()),
          std::memory_order_release);
      worker_names[i] = te::net::current_thread::Name();
      recorded.CountDown();
      release.Wait();
    });
    thread->Start();
    CHECK(thread->Started());
    CHECK(thread->Tid() > 0);
    threads.push_back(std::move(thread));
  }

  recorded.Wait();

  std::set<pid_t> unique_tids;
  const pid_t main_pid = ::getpid();
  for (int i = 0; i < kWorkerCount; ++i) {
    const pid_t tid = threads[static_cast<std::size_t>(i)]->Tid();
    CHECK(tid > 0);
    CHECK(tid != main_pid);
    CHECK(worker_tids[static_cast<std::size_t>(i)].load(
              std::memory_order_acquire) == tid);
    CHECK(ExpectStringEqual(worker_names[static_cast<std::size_t>(i)],
                            "Thread" +
                                std::to_string(created_before + i + 1),
                            "worker CurrentThread::Name"));
    unique_tids.insert(tid);
  }
  CHECK(unique_tids.size() == kWorkerCount);
  CHECK(Thread::NumCreated() == created_before + kWorkerCount);

  for (int i = 0; i < kWorkerCount; ++i) {
    release.CountDown();
  }
  for (auto& thread : threads) {
    thread->Join();
  }
}

void TestDetachedDestructorLifetime() {
  using te::net::CountDownLatch;
  using te::net::Thread;

  CountDownLatch entered(1);
  CountDownLatch release(1);
  std::atomic<bool> ran_after_destroy{false};

  {
    Thread thread([&]() {
      entered.CountDown();
      release.Wait();
      ran_after_destroy.store(true, std::memory_order_release);
    });
    thread.Start();
    entered.Wait();
  }

  release.CountDown();
  CHECK(WaitUntil(ran_after_destroy, true));
}

void TestWorkerExceptionIsContained() {
  using te::net::Thread;

  std::atomic<bool> ran{false};
  Thread thread([&]() {
    ran.store(true, std::memory_order_release);
    throw 1;
  });
  thread.Start();
  thread.Join();
  CHECK(ran.load(std::memory_order_acquire));
}

}  // namespace

int main() {
  TestCurrentThread();
  TestCountDownLatch();
  TestThreadNamingAndJoin();
  TestConcurrentThreads();
  TestDetachedDestructorLifetime();
  TestWorkerExceptionIsContained();

  if (failures != 0) {
    std::cerr << failures << " check(s) failed\n";
    return 1;
  }
  return 0;
}
