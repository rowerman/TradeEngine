#pragma once

#include <array>
#include <atomic>
#include <concepts>
#include <cstddef>
#include <memory>
#include <type_traits>
#include <utility>

namespace matchcore {

// 单生产者单消费者无锁环形队列；生产者只调用 TryPush，消费者只调用 TryPop。
template <typename T, std::size_t Capacity>
  requires std::move_constructible<T> &&
           std::assignable_from<T&, T&&> &&
           std::is_nothrow_destructible_v<T> &&
           (Capacity >= 2) &&
           ((Capacity & (Capacity - 1)) == 0)
class alignas(64) SpscRingBuffer {
 public:
  using value_type = T;
  using size_type = std::size_t;

  static_assert(std::atomic<size_type>::is_always_lock_free,
                "索引原子操作必须始终无锁");

  SpscRingBuffer() = default;
  SpscRingBuffer(const SpscRingBuffer&) = delete;
  SpscRingBuffer& operator=(const SpscRingBuffer&) = delete;
  SpscRingBuffer(SpscRingBuffer&&) = delete;
  SpscRingBuffer& operator=(SpscRingBuffer&&) = delete;

  ~SpscRingBuffer() {
    auto head = head_.load(std::memory_order_relaxed);
    const auto tail = tail_.load(std::memory_order_relaxed);
    while (head != tail) {
      std::destroy_at(SlotAt(head));
      ++head;
    }
  }

  [[nodiscard]] static constexpr size_type capacity() noexcept {
    return Capacity;
  }

  // 保留一个空槽区分满和空，因此最多保存 Capacity - 1 个元素。
  [[nodiscard]] static constexpr size_type usable_capacity() noexcept {
    return Capacity - 1;
  }

  [[nodiscard]] size_type ApproxSize() const noexcept {
    const size_type tail = tail_.load(std::memory_order_relaxed);
    const size_type head = head_.load(std::memory_order_relaxed);
    return tail >= head ? (tail - head) : 0;
  }

  template <typename U>
    requires std::constructible_from<T, U&&>
  [[nodiscard]] bool TryPush(U&& value) noexcept(
      std::is_nothrow_constructible_v<T, U&&>) {
    const auto tail = tail_.load(std::memory_order_relaxed);
    const auto next_tail = tail + 1;

    // 只有可能满时才读取消费者进度，降低生产路径的原子读开销。
    if (next_tail - producer_cached_head_ == Capacity) {
      producer_cached_head_ = head_.load(std::memory_order_acquire);
      if (next_tail - producer_cached_head_ == Capacity) {
        return false;
      }
    }

    std::construct_at(SlotAt(tail), std::forward<U>(value));
    tail_.store(next_tail, std::memory_order_release);
    return true;
  }

  [[nodiscard]] bool TryPop(T& value) noexcept(
      std::is_nothrow_move_assignable_v<T>) {
    const auto head = head_.load(std::memory_order_relaxed);

    // 本地尾部缓存命中时无需读取生产者的原子索引。
    if (head == consumer_cached_tail_) {
      consumer_cached_tail_ = tail_.load(std::memory_order_acquire);
      if (head == consumer_cached_tail_) {
        return false;
      }
    }

    T* slot = SlotAt(head);
    value = std::move(*slot);
    std::destroy_at(slot);
    head_.store(head + 1, std::memory_order_release);
    return true;
  }

 private:
  static constexpr size_type kIndexMask = Capacity - 1;

  [[nodiscard]] T* SlotAt(size_type index) noexcept {
    auto* address =
        storage_.data() + ((index & kIndexMask) * sizeof(T));
    return std::launder(reinterpret_cast<T*>(address));
  }

  // 生产者写 tail_；同缓存行缓存消费者进度。
  alignas(64) std::atomic<size_type> tail_{0};
  size_type producer_cached_head_{0};

  // 消费者写 head_；同缓存行缓存生产者进度。
  alignas(64) std::atomic<size_type> head_{0};
  size_type consumer_cached_tail_{0};

  alignas(T) std::array<std::byte, Capacity * sizeof(T)> storage_{};
};

}  // namespace matchcore
