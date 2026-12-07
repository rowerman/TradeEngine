#pragma once

#include <array>
#include <concepts>
#include <cstddef>
#include <memory>
#include <memory_resource>
#include <type_traits>
#include <utility>

namespace matchcore {

// 分片独占的非线程安全对象池，固定容量并复用预分配对象槽位。
template <typename T, std::size_t Capacity>
  requires std::is_object_v<T> &&
           std::is_nothrow_destructible_v<T> &&
           (Capacity > 0)
class OrderPool {
 public:
  using value_type = T;
  using size_type = std::size_t;

  OrderPool() {
    void* block = resource_.allocate(kBlockSize, alignof(T));
    auto* bytes = static_cast<std::byte*>(block);

    // 将整块 PMR 内存串成侵入式空闲链表。
    for (size_type index = 0; index < Capacity; ++index) {
      auto* node = std::construct_at(
          reinterpret_cast<FreeNode*>(bytes + index * sizeof(T)),
          free_head_);
      free_head_ = node;
    }
  }

  OrderPool(const OrderPool&) = delete;
  OrderPool& operator=(const OrderPool&) = delete;
  OrderPool(OrderPool&&) = delete;
  OrderPool& operator=(OrderPool&&) = delete;

  // 获取槽位并原地构造对象；池满时返回 nullptr。
  template <typename... Args>
    requires std::constructible_from<T, Args...>
  [[nodiscard]] T* Acquire(Args&&... args) {
    if (free_head_ == nullptr) {
      return nullptr;
    }

    FreeNode* node = free_head_;
    free_head_ = node->next;
    std::destroy_at(node);
    --available_;

    try {
      return std::construct_at(
          reinterpret_cast<T*>(node), std::forward<Args>(args)...);
    } catch (...) {
      free_head_ = std::construct_at(node, free_head_);
      ++available_;
      throw;
    }
  }

  // 析构对象并将槽位归还空闲链表。
  void Release(T* object) noexcept {
    std::destroy_at(object);
    free_head_ =
        std::construct_at(reinterpret_cast<FreeNode*>(object), free_head_);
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
          .max_blocks_per_chunk = 0,
          .largest_required_pool_block = 1,
      },
      &memory_source_};

  FreeNode* free_head_{nullptr};
  size_type available_{Capacity};
};

}  // namespace matchcore
