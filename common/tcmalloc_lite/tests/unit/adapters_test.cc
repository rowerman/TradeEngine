#include "te/mem/object_allocator.h"
#include "te/mem/pmr_resource.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <map>
#include <memory_resource>
#include <stdexcept>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

int g_failures = 0;

void FailingCheck(const char* file, int line, const char* expression) {
  std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", file, line, expression);
  ++g_failures;
}

#define CHECK(condition)                                                       \
  do {                                                                         \
    if (!(condition)) {                                                        \
      FailingCheck(__FILE__, __LINE__, #condition);                            \
    }                                                                          \
  } while (false)

template <typename T, std::size_t Alignment>
void TestPmrVectorAlignment() {
  static_assert(alignof(T) == Alignment);

  te::mem::TcMallocResource resource;
  std::pmr::vector<T> values(&resource);
  constexpr std::size_t kElementCount = 4097;
  for (std::size_t i = 0; i < kElementCount; ++i) {
    values.emplace_back(i);
  }

  CHECK(values.size() == kElementCount);
  for (const T& value : values) {
    const std::uintptr_t address =
        reinterpret_cast<std::uintptr_t>(&value);
    CHECK(address % Alignment == 0);
  }
}

struct alignas(16) Aligned16Element {
  explicit Aligned16Element(std::size_t input) : value(input) {}

  std::size_t value;
};

struct alignas(64) Aligned64Element {
  explicit Aligned64Element(std::size_t input) : value(input) {}

  std::size_t value;
};

void TestTcMallocResourceEquality() {
  te::mem::TcMallocResource first;
  te::mem::TcMallocResource second;
  std::pmr::memory_resource* const default_resource =
      te::mem::GetDefaultTcMallocResource();

  CHECK(&first != &second);
  CHECK(first.is_equal(second));
  CHECK(first.is_equal(*default_resource));
  CHECK(default_resource->is_equal(first));
  CHECK(!first.is_equal(*std::pmr::new_delete_resource()));
}

void TestPmrVectorAlignments() {
  te::mem::TcMallocResource resource;
  std::pmr::vector<std::max_align_t> values(&resource);
  constexpr std::size_t kElementCount = 4097;
  values.resize(kElementCount);

  CHECK(values.size() == kElementCount);
  for (const std::max_align_t& value : values) {
    const std::uintptr_t address =
        reinterpret_cast<std::uintptr_t>(&value);
    CHECK(address % alignof(std::max_align_t) == 0);
  }

  TestPmrVectorAlignment<Aligned16Element, 16>();
  TestPmrVectorAlignment<Aligned64Element, 64>();
}

void TestPmrMap() {
  te::mem::TcMallocResource resource;
  std::pmr::map<int, int> values(&resource);
  constexpr int kValueCount = 4096;

  for (int i = 0; i < kValueCount; ++i) {
    const auto result = values.emplace(i, i * 2);
    CHECK(result.second);
  }
  CHECK(values.size() == static_cast<std::size_t>(kValueCount));

  for (int i = 0; i < kValueCount; ++i) {
    const auto found = values.find(i);
    CHECK(found != values.end());
    if (found != values.end()) {
      CHECK(found->second == i * 2);
      found->second += 1;
    }
  }

  for (int i = 0; i < kValueCount; i += 2) {
    CHECK(values.erase(i) == 1);
  }
  CHECK(values.size() == static_cast<std::size_t>(kValueCount / 2));
  for (int i = 0; i < kValueCount; ++i) {
    const auto found = values.find(i);
    if (i % 2 == 0) {
      CHECK(found == values.end());
    } else {
      CHECK(found != values.end());
      if (found != values.end()) {
        CHECK(found->second == i * 2 + 1);
      }
    }
  }
}

void TestPmrUnorderedMap() {
  te::mem::TcMallocResource resource;
  std::pmr::unordered_map<int, int> values(&resource);
  constexpr int kValueCount = 4096;

  for (int i = 0; i < kValueCount; ++i) {
    const auto result = values.emplace(i, i * 3);
    CHECK(result.second);
  }
  CHECK(values.size() == static_cast<std::size_t>(kValueCount));

  for (int i = 0; i < kValueCount; ++i) {
    const auto found = values.find(i);
    CHECK(found != values.end());
    if (found != values.end()) {
      CHECK(found->second == i * 3);
      found->second += 1;
    }
  }

  for (int i = 0; i < kValueCount; i += 2) {
    CHECK(values.erase(i) == 1);
  }
  CHECK(values.size() == static_cast<std::size_t>(kValueCount / 2));
  for (int i = 0; i < kValueCount; ++i) {
    const auto found = values.find(i);
    if (i % 2 == 0) {
      CHECK(found == values.end());
    } else {
      CHECK(found != values.end());
      if (found != values.end()) {
        CHECK(found->second == i * 3 + 1);
      }
    }
  }
}

void TestAllocationFailure() {
  te::mem::TcMallocResource resource;
  bool threw = false;
  try {
    (void)resource.allocate(
        std::numeric_limits<std::size_t>::max(),
        64);
  } catch (const std::bad_alloc&) {
    threw = true;
  }
  CHECK(threw);
}

struct alignas(16) Aligned16Object {
  explicit Aligned16Object(std::size_t input) : value(input) {
    ++constructor_count;
  }

  ~Aligned16Object() {
    ++destructor_count;
  }

  static std::size_t constructor_count;
  static std::size_t destructor_count;
  std::size_t value;
};

std::size_t Aligned16Object::constructor_count = 0;
std::size_t Aligned16Object::destructor_count = 0;

struct alignas(64) Aligned64Object {
  explicit Aligned64Object(std::size_t input) : value(input) {
    ++constructor_count;
  }

  ~Aligned64Object() {
    ++destructor_count;
  }

  static std::size_t constructor_count;
  static std::size_t destructor_count;
  std::size_t value;
};

std::size_t Aligned64Object::destructor_count = 0;
std::size_t Aligned64Object::constructor_count = 0;

template <typename T, std::size_t Alignment>
void TestObjectAllocatorStress() {
  static_assert(alignof(T) == Alignment);
  static_assert(std::is_default_constructible_v<te::mem::ObjectAllocator<T>>);

  te::mem::ObjectAllocator<T> allocator;
  T* released = nullptr;
  static_assert(noexcept(allocator.Release(released)));

  const std::size_t constructors_before = T::constructor_count;
  const std::size_t destructors_before = T::destructor_count;
  constexpr std::size_t kObjectCount = 2049;
  std::vector<T*> objects;
  objects.reserve(kObjectCount);

  for (std::size_t i = 0; i < kObjectCount; ++i) {
    T* const object = allocator.Acquire(i);
    CHECK(object != nullptr);
    if (object != nullptr) {
      const std::uintptr_t address =
          reinterpret_cast<std::uintptr_t>(object);
      CHECK(address % Alignment == 0);
      CHECK(object->value == i);
      objects.push_back(object);
    }
  }

  CHECK(T::constructor_count - constructors_before == objects.size());
  CHECK(T::destructor_count == destructors_before);
  CHECK(T::constructor_count - T::destructor_count == objects.size());

  for (auto it = objects.rbegin(); it != objects.rend(); ++it) {
    allocator.Release(*it);
  }
  CHECK(T::constructor_count - constructors_before == kObjectCount);
  CHECK(T::destructor_count - destructors_before == kObjectCount);
  CHECK(T::constructor_count == T::destructor_count);

  for (std::size_t i = 0; i < kObjectCount; ++i) {
    T* const object = allocator.Acquire(i);
    CHECK(object != nullptr);
    allocator.Release(object);
  }
  CHECK(T::constructor_count - constructors_before == kObjectCount * 2);
  CHECK(T::destructor_count - destructors_before == kObjectCount * 2);
  CHECK(T::constructor_count == T::destructor_count);
}

struct ThrowingObject {
  ThrowingObject() {
    throw std::runtime_error("constructor failure");
  }

  ~ThrowingObject() {
    ++destructor_count;
  }

  static std::size_t destructor_count;
  std::byte padding[512 * 1024];
};

std::size_t ThrowingObject::destructor_count = 0;

void TestObjectAllocatorConstructorFailure() {
  te::mem::ObjectAllocator<ThrowingObject> allocator;
  const std::size_t active_spans_before =
      te::mem::GetStats().active_spans;
  bool threw = false;
  try {
    (void)allocator.Acquire();
  } catch (const std::runtime_error&) {
    threw = true;
  }

  CHECK(threw);
  CHECK(ThrowingObject::destructor_count == 0);
  CHECK(te::mem::GetStats().active_spans == active_spans_before);
}

void TestObjectAllocatorReleaseNull() {
  te::mem::ObjectAllocator<Aligned16Object> allocator;
  const std::size_t constructors_before =
      Aligned16Object::constructor_count;
  const std::size_t destructors_before =
      Aligned16Object::destructor_count;
  allocator.Release(nullptr);
  CHECK(Aligned16Object::constructor_count == constructors_before);
  CHECK(Aligned16Object::destructor_count == destructors_before);
}

}  // namespace

int main() {
  TestTcMallocResourceEquality();
  TestPmrVectorAlignments();
  TestPmrMap();
  TestPmrUnorderedMap();
  TestAllocationFailure();
  TestObjectAllocatorStress<Aligned16Object, 16>();
  TestObjectAllocatorStress<Aligned64Object, 64>();
  TestObjectAllocatorConstructorFailure();
  TestObjectAllocatorReleaseNull();

  if (g_failures != 0) {
    std::fprintf(stderr, "%d check(s) failed\n", g_failures);
    return 1;
  }
  return 0;
}
