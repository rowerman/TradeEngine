#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace feedhub {

enum class BroadcastReadStatus : std::uint8_t {
  kRead,
  kEmpty,
  kOverrun,
};

// 单生产者多消费者广播队列；每个消费者使用独立游标。
template <typename T, std::size_t Capacity>
class BroadcastRingBuffer {
  static_assert(Capacity > 0);
  static_assert(std::is_trivially_copyable_v<T>);
  static_assert(std::atomic<std::uint64_t>::is_always_lock_free);

  static constexpr std::size_t kWordCount = (sizeof(T) + 7) / 8;

  struct Slot {
    void Store(const T& value) noexcept {
      std::array<std::byte, sizeof(T)> bytes{};
      std::memcpy(bytes.data(), &value, sizeof(T));
      for (std::size_t index = 0; index < kWordCount; ++index) {
        const std::size_t offset = index * 8;
        const std::size_t remaining = sizeof(T) - offset;
        const std::size_t copy_size = remaining < 8 ? remaining : 8;
        std::uint64_t word = 0;
        std::memcpy(&word, bytes.data() + offset, copy_size);
        words_[index].store(word, std::memory_order_relaxed);
      }
    }

    void Load(T& value) const noexcept {
      std::array<std::byte, sizeof(T)> bytes{};
      for (std::size_t index = 0; index < kWordCount; ++index) {
        const std::size_t offset = index * 8;
        const std::size_t remaining = sizeof(T) - offset;
        const std::size_t copy_size = remaining < 8 ? remaining : 8;
        const std::uint64_t word =
            words_[index].load(std::memory_order_relaxed);
        std::memcpy(bytes.data() + offset, &word, copy_size);
      }
      std::memcpy(&value, bytes.data(), sizeof(T));
    }

    std::atomic<std::uint64_t> version_{0};
    std::array<std::atomic<std::uint64_t>, kWordCount> words_{};
  };

 public:
  using value_type = T;

  BroadcastRingBuffer() = default;
  BroadcastRingBuffer(const BroadcastRingBuffer&) = delete;
  BroadcastRingBuffer& operator=(const BroadcastRingBuffer&) = delete;
  BroadcastRingBuffer(BroadcastRingBuffer&&) = delete;
  BroadcastRingBuffer& operator=(BroadcastRingBuffer&&) = delete;

  class ConsumerCursor {
   public:
    using value_type = T;

    explicit ConsumerCursor(BroadcastRingBuffer& ring) : ring_(&ring) {}

    ConsumerCursor(const ConsumerCursor&) = delete;
    ConsumerCursor& operator=(const ConsumerCursor&) = delete;
    ConsumerCursor(ConsumerCursor&&) = delete;
    ConsumerCursor& operator=(ConsumerCursor&&) = delete;

    // 读取下一帧；发生覆盖时推进到当前最旧保留帧。
    [[nodiscard]] BroadcastReadStatus TryRead(T& value) noexcept {
      const std::uint64_t before =
          ring_->write_seq_.load(std::memory_order_acquire);
      if (read_seq_ >= before) {
        return BroadcastReadStatus::kEmpty;
      }
      if (before - read_seq_ > Capacity) {
        if (before > Capacity) {
          read_seq_ = before - Capacity;
        }
        return BroadcastReadStatus::kOverrun;
      }

      Slot& slot = ring_->ring_[read_seq_ % Capacity];
      const std::uint64_t expected_version = (read_seq_ + 1) * 2;
      if (slot.version_.load(std::memory_order_acquire) !=
          expected_version) {
        if (before > Capacity) {
          read_seq_ = before - Capacity;
        }
        return BroadcastReadStatus::kOverrun;
      }

      slot.Load(value);
      if (slot.version_.load(std::memory_order_acquire) !=
          expected_version) {
        const std::uint64_t overwritten_at =
            ring_->write_seq_.load(std::memory_order_acquire);
        if (overwritten_at > Capacity) {
          read_seq_ = overwritten_at - Capacity;
        }
        return BroadcastReadStatus::kOverrun;
      }

      const std::uint64_t after =
          ring_->write_seq_.load(std::memory_order_acquire);
      if (after - read_seq_ > Capacity) {
        read_seq_ = after - Capacity;
        return BroadcastReadStatus::kOverrun;
      }
      ++read_seq_;
      return BroadcastReadStatus::kRead;
    }

    // 面向统一输入通道的单条读取入口；仅成功读取时返回 true。
    [[nodiscard]] bool TryPop(T& value) noexcept {
      return TryRead(value) == BroadcastReadStatus::kRead;
    }

    [[nodiscard]] std::uint64_t read_seq() const noexcept {
      return read_seq_;
    }

   private:
    BroadcastRingBuffer* ring_;
    alignas(64) std::uint64_t read_seq_{0};
  };

  // 仅允许单生产线程调用；覆盖慢消费者尚未读取的旧槽位。
  void Publish(const T& value) noexcept {
    const std::uint64_t write_seq =
        write_seq_.load(std::memory_order_relaxed);
    Slot& slot = ring_[write_seq % Capacity];
    slot.version_.store(write_seq * 2 + 1, std::memory_order_relaxed);
    slot.Store(value);
    slot.version_.store((write_seq + 1) * 2,
                        std::memory_order_release);
    write_seq_.store(write_seq + 1, std::memory_order_release);
  }

  [[nodiscard]] std::uint64_t write_seq() const noexcept {
    return write_seq_.load(std::memory_order_acquire);
  }

  [[nodiscard]] static constexpr std::size_t capacity() noexcept {
    return Capacity;
  }

 private:
  alignas(64) std::atomic<std::uint64_t> write_seq_{0};
  alignas(64) std::array<Slot, Capacity> ring_{};
};

}  // namespace feedhub

