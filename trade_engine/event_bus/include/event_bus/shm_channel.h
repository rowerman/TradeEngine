#pragma once

#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

#include "event_bus/shm_journal.h"

namespace event_bus {

enum class ReadStatus : std::uint8_t {
  kOk,
  kEmpty,
  kOverrun,
};

namespace detail {

template <typename T>
std::span<const std::byte> ValueBytes(const T& value) noexcept {
  return {reinterpret_cast<const std::byte*>(&value), sizeof(T)};
}

template <typename T>
T LoadValue(std::span<const std::byte> source) noexcept {
  std::array<std::byte, sizeof(T)> bytes{};
  const std::size_t word_count =
      (sizeof(T) + sizeof(std::uint64_t) - 1) / sizeof(std::uint64_t);
  for (std::size_t word_index = 0; word_index < word_count; ++word_index) {
    const std::size_t offset = word_index * sizeof(std::uint64_t);
    const auto* const address =
        reinterpret_cast<const std::uint64_t*>(source.data() + offset);
    const std::uint64_t word =
        std::atomic_ref<const std::uint64_t>(*address)
            .load(std::memory_order_relaxed);
    const std::size_t remaining = sizeof(T) - offset;
    const std::size_t copy_size =
        remaining < sizeof(word) ? remaining : sizeof(word);
    std::memcpy(bytes.data() + offset, &word, copy_size);
  }

  return std::bit_cast<T>(bytes);
}

template <typename T>
bool Compatible(const ShmJournal& journal) noexcept {
  return journal.layout().slot_size() == kShmSlotSize<T>;
}

}  // namespace detail

// 单写者发布端；journal 的生命周期必须长于发布端。
template <typename T>
class ShmPublisher final {
  static_assert(std::is_trivially_copyable_v<T>,
                "ShmPublisher 仅支持可平凡复制的固定大小类型");

 public:
  explicit ShmPublisher(ShmJournal& journal) noexcept
      : journal_(journal.writable() && detail::Compatible<T>(journal)
                     ? &journal
                     : nullptr) {}

  ShmPublisher(const ShmPublisher&) = delete;
  ShmPublisher& operator=(const ShmPublisher&) = delete;
  ShmPublisher(ShmPublisher&&) = delete;
  ShmPublisher& operator=(ShmPublisher&&) = delete;

  [[nodiscard]] bool valid() const noexcept {
    return journal_ != nullptr;
  }

  // 写入失败仅发生于布局不兼容或全局序号耗尽。
  [[nodiscard]] bool TryPush(const T& value) noexcept {
    if (journal_ == nullptr) {
      return false;
    }
    return journal_->Append(detail::ValueBytes(value)).has_value();
  }

  [[nodiscard]] std::uint64_t write_seq() const noexcept {
    return journal_ == nullptr ? 0 : journal_->write_seq();
  }

 private:
  ShmJournal* journal_;
};

// 多进程订阅端；每个实例持有独立游标，单实例只应由一个线程读取。
template <typename T>
class ShmSubscriber final {
  static_assert(std::is_trivially_copyable_v<T>,
                "ShmSubscriber 仅支持可平凡复制的固定大小类型");

 public:
  explicit ShmSubscriber(
      const ShmJournal& journal,
      std::uint64_t initial_sequence = 0) noexcept
      : journal_(detail::Compatible<T>(journal) ? &journal : nullptr),
        read_seq_(initial_sequence) {}

  ShmSubscriber(const ShmSubscriber&) = delete;
  ShmSubscriber& operator=(const ShmSubscriber&) = delete;
  ShmSubscriber(ShmSubscriber&&) = delete;
  ShmSubscriber& operator=(ShmSubscriber&&) = delete;

  [[nodiscard]] bool valid() const noexcept {
    return journal_ != nullptr;
  }

  [[nodiscard]] ReadStatus TryRead(T& value) noexcept {
    if (journal_ == nullptr) {
      return ReadStatus::kOverrun;
    }

    const std::uint64_t published = journal_->write_seq();
    if (published <= read_seq_) {
      return ReadStatus::kEmpty;
    }

    const std::uint64_t capacity = journal_->layout().capacity();
    if (published - read_seq_ > capacity) {
      read_seq_ = published - capacity;
      return ReadStatus::kOverrun;
    }

    const std::uint64_t expected = read_seq_ + 1;
    const std::atomic<std::uint64_t>& commit =
        journal_->SlotCommitSequence(expected);
    if (commit.load(std::memory_order_acquire) != expected) {
      read_seq_ = journal_->write_seq();
      return ReadStatus::kOverrun;
    }

    std::atomic_thread_fence(std::memory_order_seq_cst);
    const T loaded =
        detail::LoadValue<T>(journal_->SlotPayload(expected));
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (commit.load(std::memory_order_acquire) != expected) {
      read_seq_ = journal_->write_seq();
      return ReadStatus::kOverrun;
    }

    value = loaded;
    read_seq_ = expected;
    return ReadStatus::kOk;
  }

  // Phase 0 OrderInputChannel 适配入口。
  [[nodiscard]] bool TryPop(T& value) noexcept {
    return TryRead(value) == ReadStatus::kOk;
  }

  [[nodiscard]] std::uint64_t read_seq() const noexcept {
    return read_seq_;
  }

 private:
  const ShmJournal* journal_;
  alignas(64) std::uint64_t read_seq_;
};

}  // namespace event_bus
