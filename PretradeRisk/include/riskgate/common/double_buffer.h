#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <thread>
#include <utility>

namespace riskgate {

// 读多写少的双缓冲；读线程无锁，写线程串行更新非活跃槽。
template <typename T>
class DoubleBuffer {
 public:
  class ReadGuard {
   public:
    ReadGuard(const ReadGuard&) = delete;
    ReadGuard& operator=(const ReadGuard&) = delete;

    ReadGuard(ReadGuard&& other) noexcept
        : owner_(std::exchange(other.owner_, nullptr)),
          slot_index_(other.slot_index_) {}

    ReadGuard& operator=(ReadGuard&& other) noexcept {
      if (this != &other) {
        Release();
        owner_ = std::exchange(other.owner_, nullptr);
        slot_index_ = other.slot_index_;
      }
      return *this;
    }

    ~ReadGuard() { Release(); }

    const T& operator*() const noexcept { return owner_->slots_[slot_index_].value; }

    const T* operator->() const noexcept {
      return &owner_->slots_[slot_index_].value;
    }

   private:
    friend class DoubleBuffer;

    ReadGuard(const DoubleBuffer* owner, std::size_t slot_index) noexcept
        : owner_(owner), slot_index_(slot_index) {}

    void Release() noexcept {
      if (owner_ != nullptr) {
        owner_->slots_[slot_index_].readers.fetch_sub(
            1, std::memory_order_release);
        owner_ = nullptr;
      }
    }

    const DoubleBuffer* owner_{nullptr};
    std::size_t slot_index_{0};
  };

  DoubleBuffer() : DoubleBuffer(T{}) {}

  explicit DoubleBuffer(const T& initial_value) {
    slots_[0].value = initial_value;
  }

  explicit DoubleBuffer(T&& initial_value) {
    slots_[0].value = std::move(initial_value);
  }

  DoubleBuffer(const DoubleBuffer&) = delete;
  DoubleBuffer& operator=(const DoubleBuffer&) = delete;
  DoubleBuffer(DoubleBuffer&&) = delete;
  DoubleBuffer& operator=(DoubleBuffer&&) = delete;

  ReadGuard AcquireRead() const {
    for (;;) {
      const std::uint32_t slot_index =
          active_.load(std::memory_order_acquire);
      slots_[slot_index].readers.fetch_add(1, std::memory_order_acquire);
      if (active_.load(std::memory_order_acquire) == slot_index) {
        return ReadGuard(this, slot_index);
      }
      slots_[slot_index].readers.fetch_sub(1, std::memory_order_release);
    }
  }

  void Update(const T& new_value) {
    WriterGate writer_gate(writer_gate_);
    const std::uint32_t active_slot =
        active_.load(std::memory_order_acquire);
    const std::uint32_t inactive_slot = active_slot ^ 1U;

    while (slots_[inactive_slot].readers.load(std::memory_order_acquire) != 0) {
      std::this_thread::yield();
    }

    slots_[inactive_slot].value = new_value;
    active_.store(inactive_slot, std::memory_order_release);
  }

 private:
  struct alignas(64) Slot {
    alignas(64) std::atomic<std::uint32_t> readers{0};
    alignas(64) T value{};
  };

  class WriterGate {
   public:
    explicit WriterGate(std::atomic_flag& gate) : gate_(gate) {
      while (gate_.test_and_set(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
    }

    WriterGate(const WriterGate&) = delete;
    WriterGate& operator=(const WriterGate&) = delete;

    ~WriterGate() { gate_.clear(std::memory_order_release); }

   private:
    std::atomic_flag& gate_;
  };

  mutable std::array<Slot, 2> slots_;
  alignas(64) std::atomic<std::uint32_t> active_{0};
  alignas(64) std::atomic_flag writer_gate_ = ATOMIC_FLAG_INIT;
};

}  // namespace riskgate
