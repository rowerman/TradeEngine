#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <new>
#include <type_traits>
#include <utility>
#include <vector>

namespace common_ds {

// 有界多生产者单消费者无锁队列；多个线程调用 Push，唯一消费者调用 TryPop/PopBatch。
template <typename T, std::size_t Capacity>
class alignas(64) LockFreeMpscQueue {
  static_assert(std::is_copy_constructible_v<T> &&
                    std::is_nothrow_copy_constructible_v<T>,
                "LockFreeMpscQueue requires nothrow copy-constructible T");
  static_assert(std::is_nothrow_move_constructible_v<T>,
                "LockFreeMpscQueue requires nothrow move-constructible T");
  static_assert(std::is_nothrow_destructible_v<T>,
                "LockFreeMpscQueue requires nothrow destructible T");
  static_assert(Capacity >= 2, "LockFreeMpscQueue Capacity must be >= 2");
  static_assert((Capacity & (Capacity - 1)) == 0,
                "LockFreeMpscQueue Capacity must be a power of two");

 public:
  using value_type = T;
  using size_type = std::size_t;

  static_assert(std::atomic<size_type>::is_always_lock_free,
                "序号原子操作必须始终无锁");

  LockFreeMpscQueue() {
    for (size_type index = 0; index < Capacity; ++index) {
      cells_[index].sequence.store(index, std::memory_order_relaxed);
    }
  }

  LockFreeMpscQueue(const LockFreeMpscQueue&) = delete;
  LockFreeMpscQueue& operator=(const LockFreeMpscQueue&) = delete;
  LockFreeMpscQueue(LockFreeMpscQueue&&) = delete;
  LockFreeMpscQueue& operator=(LockFreeMpscQueue&&) = delete;

  ~LockFreeMpscQueue() {
    auto position = dequeue_position_.load(std::memory_order_relaxed);
    while (true) {
      Cell& cell = CellAt(position);
      if (cell.sequence.load(std::memory_order_acquire) != position + 1) {
        break;
      }
      DataAt(cell)->~T();
      cell.sequence.store(position + Capacity, std::memory_order_release);
      ++position;
    }
  }

  [[nodiscard]] static constexpr size_type capacity() noexcept {
    return Capacity;
  }

  [[nodiscard]] static constexpr size_type usable_capacity() noexcept {
    return Capacity;
  }

  [[nodiscard]] size_type ApproxSize() const noexcept {
    const size_type enq = enqueue_position_.load(std::memory_order_relaxed);
    const size_type deq = dequeue_position_.load(std::memory_order_relaxed);
    return enq >= deq ? (enq - deq) : 0;
  }

  // 队列满时返回 false；成功预约的槽位不会因构造异常而留下空洞。
  [[nodiscard]] bool Push(const T& value) noexcept {
    auto position = enqueue_position_.load(std::memory_order_relaxed);

    for (;;) {
      Cell& cell = CellAt(position);
      const auto sequence = cell.sequence.load(std::memory_order_acquire);
      const auto distance = static_cast<std::intptr_t>(sequence - position);

      if (distance == 0) {
        if (enqueue_position_.compare_exchange_weak(
                position, position + 1, std::memory_order_relaxed)) {
          ::new (static_cast<void*>(cell.storage.data())) T(value);
          cell.sequence.store(position + 1, std::memory_order_release);
          return true;
        }
      } else if (distance < 0) {
        return false;
      } else {
        position = enqueue_position_.load(std::memory_order_relaxed);
      }
    }
  }

  // 单消费者从队首读取一条消息；空队列返回 false。
  template <typename U = T,
            typename = std::enable_if_t<std::is_assignable_v<U&, U&&> &&
                                        std::is_nothrow_assignable_v<U&, U&&>>>
  [[nodiscard]] bool TryPop(T& value) noexcept {
    const auto position = dequeue_position_.load(std::memory_order_relaxed);
    Cell& cell = CellAt(position);
    if (cell.sequence.load(std::memory_order_acquire) != position + 1) {
      return false;
    }

    T* data = DataAt(cell);
    value = std::move(*data);
    data->~T();
    cell.sequence.store(position + Capacity, std::memory_order_release);
    dequeue_position_.store(position + 1, std::memory_order_relaxed);
    return true;
  }

  // 按 FIFO 取出至多 max_batch 条消息；输出容器会先被清空。
  [[nodiscard]] size_type PopBatch(std::vector<T>& output,
                                   size_type max_batch) {
    output.clear();
    if (max_batch == 0) {
      return 0;
    }
    if (output.capacity() < max_batch) {
      output.reserve(max_batch);
    }

    auto position = dequeue_position_.load(std::memory_order_relaxed);
    size_type count = 0;
    while (count < max_batch) {
      Cell& cell = CellAt(position);
      if (cell.sequence.load(std::memory_order_acquire) != position + 1) {
        break;
      }

      T* data = DataAt(cell);
      output.emplace_back(std::move(*data));
      data->~T();
      cell.sequence.store(position + Capacity, std::memory_order_release);
      ++position;
      ++count;
    }

    dequeue_position_.store(position, std::memory_order_relaxed);
    return count;
  }

 private:
  static constexpr size_type kIndexMask = Capacity - 1;

  struct alignas(64) Cell {
    std::atomic<size_type> sequence{0};
    alignas(T) std::array<std::byte, sizeof(T)> storage{};
  };

  [[nodiscard]] Cell& CellAt(size_type position) noexcept {
    return cells_[position & kIndexMask];
  }

  [[nodiscard]] static T* DataAt(Cell& cell) noexcept {
    return std::launder(reinterpret_cast<T*>(cell.storage.data()));
  }

  // 多个生产者竞争写入口位置。
  alignas(64) std::atomic<size_type> enqueue_position_{0};
  std::array<Cell, Capacity> cells_{};

  // 唯一消费者独占出口位置。
  alignas(64) std::atomic<size_type> dequeue_position_{0};
};

}  // namespace common_ds
