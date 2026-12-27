#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <utility>

#include "common_ds/spin_wait.h"

namespace common_ds {

// 读多写少双缓冲；读者无锁读取当前活跃槽，写者串行更新没有读者的非活跃槽。
template <typename T>
class DoubleBuffer {
 private:
  class WriterGate {
   public:
    explicit WriterGate(std::atomic_flag& gate) : gate_(gate) {
      SpinWait wait;
      while (gate_.test_and_set(std::memory_order_acquire)) {
        wait.Wait();
      }
    }

    WriterGate(const WriterGate&) = delete;
    WriterGate& operator=(const WriterGate&) = delete;

    ~WriterGate() { gate_.clear(std::memory_order_release); }

   private:
    std::atomic_flag& gate_;
  };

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

    const T& operator*() const noexcept {
      return owner_->slots_[slot_index_].value;
    }

    const T* operator->() const noexcept {
      return &owner_->slots_[slot_index_].value;
    }

   private:
    friend class DoubleBuffer;

    ReadGuard(const DoubleBuffer* owner, std::uint32_t slot_index) noexcept
        : owner_(owner), slot_index_(slot_index) {}

    void Release() noexcept {
      if (owner_ != nullptr) {
        owner_->slots_[slot_index_].readers.fetch_sub(
            1, std::memory_order_release);
        owner_ = nullptr;
      }
    }

    const DoubleBuffer* owner_{nullptr};
    std::uint32_t slot_index_{0};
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

  [[nodiscard]] ReadGuard AcquireRead() const noexcept {
    for (;;) {
      const std::uint32_t slot_index = active_.load(std::memory_order_acquire);
      // Dekker seq_cst: reader's fetch_add and validation load share a total
      // order with writer's readers load and active_ store, preventing both
      // from observing the stale/zero side for the same slot.
      slots_[slot_index].readers.fetch_add(1, std::memory_order_seq_cst);
      if (active_.load(std::memory_order_seq_cst) == slot_index) {
        return ReadGuard(this, slot_index);
      }
      slots_[slot_index].readers.fetch_sub(1, std::memory_order_release);
    }
  }

  void Update(const T& new_value) {
    WriterGate writer_gate(writer_gate_);
    SpinWait wait;
    const std::uint32_t active_slot = active_.load(std::memory_order_acquire);
    const std::uint32_t inactive_slot = active_slot ^ 1U;
    // Dekker seq_cst prevents store-load reordering with AcquireRead() so a
    // reader cannot validate the old slot after the writer sees readers == 0.
    while (slots_[inactive_slot].readers.load(std::memory_order_seq_cst) != 0) {
      wait.Wait();
    }

    slots_[inactive_slot].value = new_value;
    active_.store(inactive_slot, std::memory_order_seq_cst);
  }

 private:
  struct alignas(64) Slot {
    std::atomic<std::uint32_t> readers{0};
    alignas(64) T value{};
  };

  mutable std::array<Slot, 2> slots_;
  alignas(64) mutable std::atomic<std::uint32_t> active_{0};
  alignas(64) std::atomic_flag writer_gate_ = ATOMIC_FLAG_INIT;
};

}  // namespace common_ds
