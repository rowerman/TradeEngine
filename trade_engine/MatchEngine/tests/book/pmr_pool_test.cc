#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <new>
#include <stdexcept>

#include <gtest/gtest.h>

#include "matchcore/book/pmr_pool.h"

namespace {

std::atomic<bool> count_allocations{false};
std::atomic<std::size_t> allocation_count{0};

class PooledObject {
 public:
  explicit PooledObject(std::uint64_t value) : value_(value) {
    live_count.fetch_add(1, std::memory_order_relaxed);
  }

  ~PooledObject() { live_count.fetch_sub(1, std::memory_order_relaxed); }

  [[nodiscard]] std::uint64_t value() const noexcept { return value_; }

  inline static std::atomic<std::size_t> live_count{0};

 private:
  std::uint64_t value_;
  std::array<std::byte, 56> payload_{};
};

struct ThrowingObject {
  explicit ThrowingObject(bool should_throw) {
    if (should_throw) {
      throw std::runtime_error("construction failed");
    }
  }

  std::uint64_t padding{0};
};

}  // namespace

void* operator new(std::size_t size) {
  if (count_allocations.load(std::memory_order_relaxed)) {
    allocation_count.fetch_add(1, std::memory_order_relaxed);
  }
  if (void* pointer = std::malloc(size == 0 ? 1 : size)) {
    return pointer;
  }
  throw std::bad_alloc();
}

void* operator new[](std::size_t size) {
  return ::operator new(size);
}

void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
  try {
    return ::operator new(size);
  } catch (...) {
    return nullptr;
  }
}

void* operator new[](std::size_t size, const std::nothrow_t&) noexcept {
  try {
    return ::operator new(size);
  } catch (...) {
    return nullptr;
  }
}

void operator delete(void* pointer) noexcept { std::free(pointer); }

void operator delete[](void* pointer) noexcept { std::free(pointer); }

void operator delete(void* pointer, const std::nothrow_t&) noexcept {
  std::free(pointer);
}

void operator delete[](void* pointer, const std::nothrow_t&) noexcept {
  std::free(pointer);
}

void operator delete(void* pointer, std::size_t) noexcept {
  std::free(pointer);
}

void operator delete[](void* pointer, std::size_t) noexcept {
  std::free(pointer);
}

namespace {

TEST(OrderPoolTest, EnforcesCapacityAndInvokesObjectLifetime) {
  constexpr std::size_t kCapacity = 8;
  matchcore::OrderPool<PooledObject, kCapacity> pool;
  std::array<PooledObject*, kCapacity> objects{};

  for (std::size_t index = 0; index < kCapacity; ++index) {
    objects[index] = pool.Acquire(index);
    ASSERT_NE(objects[index], nullptr);
    EXPECT_EQ(objects[index]->value(), index);
  }

  EXPECT_EQ(pool.available(), 0U);
  EXPECT_EQ(PooledObject::live_count.load(), kCapacity);
  EXPECT_EQ(pool.Acquire(kCapacity), nullptr);

  for (auto* object : objects) {
    pool.Release(object);
  }

  EXPECT_EQ(pool.available(), kCapacity);
  EXPECT_EQ(PooledObject::live_count.load(), 0U);
}

TEST(OrderPoolTest, ReturnsSlotWhenConstructionThrows) {
  matchcore::OrderPool<ThrowingObject, 1> pool;

  EXPECT_THROW(static_cast<void>(pool.Acquire(true)), std::runtime_error);
  EXPECT_EQ(pool.available(), 1U);

  ThrowingObject* object = pool.Acquire(false);
  ASSERT_NE(object, nullptr);
  pool.Release(object);
  EXPECT_EQ(pool.available(), 1U);
}

TEST(OrderPoolTest, HotPathPerformsNoGlobalHeapAllocation) {
  constexpr std::uint64_t kIterations = 500'000;
  bool hot_path_ok = true;

  allocation_count.store(0, std::memory_order_relaxed);
  count_allocations.store(true, std::memory_order_relaxed);
  {
    matchcore::OrderPool<PooledObject, 1024> pool;
    for (std::uint64_t value = 0; value < kIterations; ++value) {
      PooledObject* object = pool.Acquire(value);
      if (object == nullptr) {
        hot_path_ok = false;
        break;
      }
      hot_path_ok = hot_path_ok && object->value() == value;
      pool.Release(object);
    }
    hot_path_ok =
        hot_path_ok && pool.available() == pool.capacity() &&
        PooledObject::live_count.load() == 0;
  }
  count_allocations.store(false, std::memory_order_relaxed);

  EXPECT_TRUE(hot_path_ok);
  EXPECT_EQ(allocation_count.load(), 0U);
}

}  // namespace
