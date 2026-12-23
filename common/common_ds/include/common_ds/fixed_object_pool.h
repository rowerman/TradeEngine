#pragma once

#include <array>
#include <cstddef>
#include <memory_resource>
#include <new>
#include <type_traits>
#include <utility>

namespace common_ds {

// 线程独占的非线程安全固定容量对象池，基于 PMR 预分配内存与侵入式空闲链表。
template <typename T, std::size_t Capacity>
class FixedObjectPool {
  static_assert(std::is_object_v<T>, "FixedObjectPool requires object type T");
  static_assert(std::is_nothrow_destructible_v<T>,
                "FixedObjectPool requires nothrow destructible T");
  static_assert(Capacity > 0, "FixedObjectPool Capacity must be > 0");

 public:
  using value_type = T;
  using size_type = std::size_t;

  FixedObjectPool() {
    void* block = resource_.allocate(kBlockSize, alignof(T));
    auto* bytes = static_cast<std::byte*>(block);

    // 将整块 PMR 内存串成侵入式空闲链表。
    for (size_type index = 0; index < Capacity; ++index) {
      auto* slot = static_cast<void*>(bytes + index * sizeof(T));
      free_head_ = ::new (slot) FreeNode(free_head_);
    }
  }

  FixedObjectPool(const FixedObjectPool&) = delete;
  FixedObjectPool& operator=(const FixedObjectPool&) = delete;
  FixedObjectPool(FixedObjectPool&&) = delete;
  FixedObjectPool& operator=(FixedObjectPool&&) = delete;

  // 获取槽位并原地构造对象；池满时返回 nullptr。
  template <typename... Args,
            typename = std::enable_if_t<std::is_constructible_v<T, Args...>>>
  [[nodiscard]] T* Acquire(Args&&... args) {
    if (free_head_ == nullptr) {
      return nullptr;
    }

    FreeNode* node = free_head_;
    free_head_ = node->next;
    node->~FreeNode();
    --available_;

    try {
      return ::new (static_cast<void*>(node)) T(std::forward<Args>(args)...);
    } catch (...) {
      free_head_ = ::new (static_cast<void*>(node)) FreeNode(free_head_);
      ++available_;
      throw;
    }
  }

  // 析构对象并将槽位归还空闲链表。
  void Release(T* object) noexcept {
    object->~T();
    free_head_ = ::new (static_cast<void*>(object)) FreeNode(free_head_);
    ++available_;
  }

  [[nodiscard]] static constexpr size_type capacity() noexcept {
    return Capacity;
  }

  [[nodiscard]] size_type available() const noexcept { return available_; }

 private:
  struct FreeNode {
    explicit FreeNode(FreeNode* next_node) noexcept : next(next_node) {}

    FreeNode* next;
  };

  static_assert(sizeof(T) >= sizeof(FreeNode),
                "对象槽位必须足以存放空闲链表指针");
  static_assert(alignof(T) >= alignof(FreeNode),
                "对象槽位必须满足空闲链表指针对齐");

  static constexpr size_type kBlockSize = Capacity * sizeof(T);
  static constexpr size_type kBufferAlignment =
      alignof(T) > alignof(std::max_align_t) ? alignof(T)
                                             : alignof(std::max_align_t);
  // 预留标准库池资源的控制结构空间，保证上游不会回退到默认堆。
  static constexpr size_type kPmrMetadataBytes = 4096;
  static constexpr size_type kBufferSize =
      kBlockSize + kBufferAlignment + kPmrMetadataBytes;

  alignas(kBufferAlignment) std::array<std::byte, kBufferSize> buffer_{};
  std::pmr::monotonic_buffer_resource memory_source_{
      buffer_.data(), buffer_.size(), std::pmr::null_memory_resource()};

  // 整块分配越过分级池，由侵入式空闲链表负责 O(1) 槽位复用。
  std::pmr::unsynchronized_pool_resource resource_{
      std::pmr::pool_options{
          /*max_blocks_per_chunk=*/0,
          /*largest_required_pool_block=*/1,
      },
      &memory_source_};

  FreeNode* free_head_{nullptr};
  size_type available_{Capacity};
};

}  // namespace common_ds
