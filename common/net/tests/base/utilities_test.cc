#include "te/net/base/countdown_latch.h"
#include "te/net/base/singleton.h"
#include "te/net/base/thread_local.h"
#include "te/net/base/thread_local_singleton.h"
#include "te/net/base/weak_callback.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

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

#define CHECK(expression) Check((expression), #expression, __LINE__)

class WeakCallbackTarget {
 public:
  explicit WeakCallbackTarget(std::atomic<bool>* destroyed)
      : destroyed_(destroyed) {}

  ~WeakCallbackTarget() {
    if (destroyed_ != nullptr) {
      destroyed_->store(true, std::memory_order_release);
    }
  }

  void Add(int value) {
    ++calls;
    sum += value;
  }

  void Append(const std::string& value) {
    ++calls;
    text += value;
  }

  void Consume(std::unique_ptr<int> value) {
    ++calls;
    moved_value = value != nullptr ? *value : 0;
  }

  void Increment(int& value) {
    ++calls;
    ++value;
  }

  void ResetOwner(std::shared_ptr<WeakCallbackTarget>& owner,
                  int& value_after_reset) {
    ++calls;
    owner.reset();
    sum = 77;
    value_after_reset = sum;
  }

  int calls = 0;
  int sum = 0;
  int moved_value = 0;
  std::string text;

 private:
  std::atomic<bool>* destroyed_;
};

class ConstWeakCallbackTarget {
 public:
  explicit ConstWeakCallbackTarget(std::atomic<bool>* destroyed)
      : destroyed_(destroyed) {}

  ~ConstWeakCallbackTarget() {
    if (destroyed_ != nullptr) {
      destroyed_->store(true, std::memory_order_release);
    }
  }

  void Add(int value) const {
    ++calls;
    sum += value;
  }

  mutable int calls = 0;
  mutable int sum = 0;

 private:
  std::atomic<bool>* destroyed_;
};

void TestWeakCallback() {
  std::atomic<bool> destroyed{false};
  std::shared_ptr<WeakCallbackTarget> target =
      std::make_shared<WeakCallbackTarget>(&destroyed);

  const auto add = te::net::MakeWeakCallback(target, &WeakCallbackTarget::Add);
  const auto append =
      te::net::MakeWeakCallback(target, &WeakCallbackTarget::Append);
  const auto consume =
      te::net::MakeWeakCallback(target, &WeakCallbackTarget::Consume);
  const auto increment =
      te::net::MakeWeakCallback(target, &WeakCallbackTarget::Increment);

  add(3);
  add(4);
  int x = 3;
  add(x);
  append("hello");
  const std::string suffix = " world";
  append(suffix);
  consume(std::make_unique<int>(42));
  int incremented = 41;
  increment(incremented);

  CHECK(target->calls == 7);
  CHECK(target->sum == 10);
  CHECK(target->text == "hello world");
  CHECK(target->moved_value == 42);
  CHECK(incremented == 42);

  target.reset();
  CHECK(destroyed.load(std::memory_order_acquire));
  add(10);
  append("expired");
  consume(std::make_unique<int>(7));
  increment(incremented);
  CHECK(incremented == 42);

  std::atomic<bool> const_destroyed{false};
  std::shared_ptr<ConstWeakCallbackTarget> const_target =
      std::make_shared<ConstWeakCallbackTarget>(&const_destroyed);
  const auto const_add = te::net::MakeWeakCallback(
      const_target, &ConstWeakCallbackTarget::Add);
  const_add(6);
  const_add(7);
  CHECK(const_target->calls == 2);
  CHECK(const_target->sum == 13);

  const_target.reset();
  CHECK(const_destroyed.load(std::memory_order_acquire));
  const_add(8);

  std::atomic<bool> immutable_destroyed{false};
  std::shared_ptr<const ConstWeakCallbackTarget> immutable_target =
      std::make_shared<ConstWeakCallbackTarget>(&immutable_destroyed);
  const auto immutable_add = te::net::MakeWeakCallback(
      immutable_target, &ConstWeakCallbackTarget::Add);
  immutable_add(9);
  CHECK(immutable_target->calls == 1);
  CHECK(immutable_target->sum == 9);
  immutable_target.reset();
  CHECK(immutable_destroyed.load(std::memory_order_acquire));
  immutable_add(10);

  std::atomic<bool> reset_destroyed{false};
  std::shared_ptr<WeakCallbackTarget> reset_target =
      std::make_shared<WeakCallbackTarget>(&reset_destroyed);
  const auto reset_owner = te::net::MakeWeakCallback(
      reset_target, &WeakCallbackTarget::ResetOwner);
  int value_after_reset = 0;
  reset_owner(reset_target, value_after_reset);
  CHECK(reset_target == nullptr);
  CHECK(value_after_reset == 77);
  CHECK(reset_destroyed.load(std::memory_order_acquire));
}

class SingletonProbe {
 public:
  SingletonProbe() {
    constructions.fetch_add(1, std::memory_order_acq_rel);
  }

  int value = 42;
  static inline std::atomic<int> constructions{0};
};

void TestSingleton() {
  SingletonProbe::constructions.store(0, std::memory_order_relaxed);
  constexpr int kThreadCount = 16;
  std::array<std::uintptr_t, kThreadCount> addresses{};
  te::net::CountDownLatch ready(kThreadCount);
  te::net::CountDownLatch start(1);
  std::vector<std::thread> workers;
  workers.reserve(kThreadCount);

  for (int i = 0; i < kThreadCount; ++i) {
    workers.emplace_back([&, i]() {
      ready.CountDown();
      start.Wait();
      SingletonProbe& first = te::net::Singleton<SingletonProbe>::Instance();
      SingletonProbe& second = te::net::Singleton<SingletonProbe>::Instance();
      CHECK(&first == &second);
      CHECK(first.value == 42);
      addresses[static_cast<std::size_t>(i)] =
          reinterpret_cast<std::uintptr_t>(&first);
    });
  }

  ready.Wait();
  start.CountDown();
  for (std::thread& worker : workers) {
    worker.join();
  }

  CHECK(SingletonProbe::constructions.load(std::memory_order_acquire) == 1);
  for (int i = 1; i < kThreadCount; ++i) {
    CHECK(addresses[static_cast<std::size_t>(i)] == addresses[0]);
  }
}

class ThreadLocalProbe {
 public:
  ThreadLocalProbe() {
    constructions.fetch_add(1, std::memory_order_acq_rel);
  }

  ~ThreadLocalProbe() {
    destructions.fetch_add(1, std::memory_order_acq_rel);
  }

  int value = 0;
  static inline std::atomic<int> constructions{0};
  static inline std::atomic<int> destructions{0};
};

void TestThreadLocal() {
  ThreadLocalProbe::constructions.store(0, std::memory_order_relaxed);
  ThreadLocalProbe::destructions.store(0, std::memory_order_relaxed);
  constexpr int kThreadCount = 8;

  {
    te::net::ThreadLocal<ThreadLocalProbe> local;
    CHECK(ThreadLocalProbe::constructions.load(std::memory_order_acquire) == 0);

    std::array<std::uintptr_t, kThreadCount> addresses{};
    te::net::CountDownLatch all_created(kThreadCount);
    te::net::CountDownLatch release(kThreadCount);
    std::vector<std::thread> workers;
    workers.reserve(kThreadCount);

    for (int i = 0; i < kThreadCount; ++i) {
      workers.emplace_back([&, i]() {
        ThreadLocalProbe& first = local.Value();
        ThreadLocalProbe& second = local.Value();
        CHECK(&first == &second);
        first.value = i + 1;
        addresses[static_cast<std::size_t>(i)] =
            reinterpret_cast<std::uintptr_t>(&first);

        all_created.CountDown();
        release.Wait();
        CHECK(local.Value().value == i + 1);
      });
    }

    all_created.Wait();
    CHECK(ThreadLocalProbe::constructions.load(std::memory_order_acquire) ==
          kThreadCount);
    CHECK(ThreadLocalProbe::destructions.load(std::memory_order_acquire) == 0);

    for (int i = 0; i < kThreadCount; ++i) {
      release.CountDown();
    }
    for (std::thread& worker : workers) {
      worker.join();
    }

    const int constructed =
        ThreadLocalProbe::constructions.load(std::memory_order_acquire);
    const int destroyed =
        ThreadLocalProbe::destructions.load(std::memory_order_acquire);
    CHECK(constructed == kThreadCount);
    CHECK(destroyed == constructed);

    const std::set<std::uintptr_t> unique_addresses(addresses.begin(),
                                                    addresses.end());
    CHECK(unique_addresses.size() == kThreadCount);
  }
}

class ThreadLocalSingletonProbe {
 public:
  ThreadLocalSingletonProbe();
  ~ThreadLocalSingletonProbe();

  int value = 0;
  static inline std::atomic<int> constructions{0};
  static inline std::atomic<int> destructions{0};
  static inline std::atomic<int> non_null_pointer_destructions{0};
};

inline ThreadLocalSingletonProbe::ThreadLocalSingletonProbe() {
  constructions.fetch_add(1, std::memory_order_acq_rel);
}

inline ThreadLocalSingletonProbe::~ThreadLocalSingletonProbe() {
  if (te::net::ThreadLocalSingleton<ThreadLocalSingletonProbe>::Pointer() !=
      nullptr) {
    non_null_pointer_destructions.fetch_add(1, std::memory_order_acq_rel);
  }
  destructions.fetch_add(1, std::memory_order_acq_rel);
}

void TestThreadLocalSingleton() {
  ThreadLocalSingletonProbe::constructions.store(0,
                                                 std::memory_order_relaxed);
  ThreadLocalSingletonProbe::destructions.store(0, std::memory_order_relaxed);
  ThreadLocalSingletonProbe::non_null_pointer_destructions.store(
      0, std::memory_order_relaxed);
  using SingletonType =
      te::net::ThreadLocalSingleton<ThreadLocalSingletonProbe>;

  CHECK(SingletonType::Pointer() == nullptr);
  CHECK(ThreadLocalSingletonProbe::constructions.load(
            std::memory_order_acquire) == 0);

  constexpr int kThreadCount = 8;
  std::array<std::uintptr_t, kThreadCount> addresses{};
  te::net::CountDownLatch all_created(kThreadCount);
  te::net::CountDownLatch release(kThreadCount);
  std::vector<std::thread> workers;
  workers.reserve(kThreadCount);

  for (int i = 0; i < kThreadCount; ++i) {
    workers.emplace_back([&, i]() {
      CHECK(SingletonType::Pointer() == nullptr);
      ThreadLocalSingletonProbe& instance = SingletonType::Instance();
      CHECK(SingletonType::Pointer() == &instance);
      CHECK(&SingletonType::Instance() == &instance);
      instance.value = i + 1;
      addresses[static_cast<std::size_t>(i)] =
          reinterpret_cast<std::uintptr_t>(&instance);

      all_created.CountDown();
      release.Wait();
      CHECK(SingletonType::Pointer() == &instance);
      CHECK(SingletonType::Instance().value == i + 1);
    });
  }

  all_created.Wait();
  CHECK(ThreadLocalSingletonProbe::constructions.load(
            std::memory_order_acquire) == kThreadCount);
  CHECK(ThreadLocalSingletonProbe::destructions.load(
            std::memory_order_acquire) == 0);

  for (int i = 0; i < kThreadCount; ++i) {
    release.CountDown();
  }
  for (std::thread& worker : workers) {
    worker.join();
  }

  const int constructed = ThreadLocalSingletonProbe::constructions.load(
      std::memory_order_acquire);
  const int destroyed = ThreadLocalSingletonProbe::destructions.load(
      std::memory_order_acquire);
  CHECK(constructed == kThreadCount);
  CHECK(destroyed == constructed);
  CHECK(ThreadLocalSingletonProbe::non_null_pointer_destructions.load(
            std::memory_order_acquire) == 0);

  const std::set<std::uintptr_t> unique_addresses(addresses.begin(),
                                                  addresses.end());
  CHECK(unique_addresses.size() == kThreadCount);
  CHECK(SingletonType::Pointer() == nullptr);

  ThreadLocalSingletonProbe& main_instance = SingletonType::Instance();
  CHECK(SingletonType::Pointer() == &main_instance);
  CHECK(&SingletonType::Instance() == &main_instance);
  main_instance.value = 99;
  CHECK(main_instance.value == 99);
}

}  // namespace

int main() {
  TestWeakCallback();
  TestSingleton();
  TestThreadLocal();
  TestThreadLocalSingleton();

  const int failed = failures.load(std::memory_order_acquire);
  if (failed != 0) {
    std::cerr << failed << " check(s) failed\n";
    return 1;
  }
  return 0;
}
