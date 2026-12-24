#pragma once

#include "te/mem/tcmalloc_lite.h"

#include <cstddef>
#include <new>
#include <utility>

namespace te::mem {

template <typename T>
class ObjectAllocator {
 public:
  ObjectAllocator() noexcept = default;

  template <typename... Args>
  [[nodiscard]] T* Acquire(Args&&... args) {
    void* const mem = AllocateAligned(sizeof(T), alignof(T));
    if (mem == nullptr) {
      throw std::bad_alloc();
    }
    try {
      return ::new (mem) T(std::forward<Args>(args)...);
    } catch (...) {
      DeallocateAligned(mem, sizeof(T), alignof(T));
      throw;
    }
  }

  void Release(T* ptr) noexcept {
    if (ptr == nullptr) {
      return;
    }
    ptr->~T();
    DeallocateAligned(ptr, sizeof(T), alignof(T));
  }
};

}  // namespace te::mem
