#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <type_traits>

namespace event_bus {

inline constexpr std::uint64_t kShmJournalMagic = 0x544553484D4A524EULL;
inline constexpr std::uint32_t kShmJournalVersion = 1;
inline constexpr std::size_t kShmHeaderBytes = 4096;
inline constexpr std::size_t kShmCommitBytes = 64;
inline constexpr std::size_t kShmSlotAlignment = 64;

static_assert(std::atomic<std::uint64_t>::is_always_lock_free);

// 共享内存日志控制头；元数据初始化完成后不再修改。
struct alignas(kShmHeaderBytes) ShmHeader {
  std::atomic<std::uint64_t> magic{0};
  std::uint32_t version{0};
  std::uint32_t reserved0{0};
  std::uint64_t slot_size{0};
  std::uint64_t capacity{0};
  alignas(64) std::atomic<std::uint64_t> write_seq{0};
  alignas(64) std::atomic<std::uint64_t> active_epoch{0};
  std::array<std::byte,
             kShmHeaderBytes -
                 (2 * kShmSlotAlignment + sizeof(std::uint64_t))>
      reserved{};
};

static_assert(std::is_standard_layout_v<ShmHeader>);
static_assert(sizeof(ShmHeader) == kShmHeaderBytes);
static_assert(alignof(ShmHeader) == kShmHeaderBytes);
static_assert(offsetof(ShmHeader, slot_size) == 16);
static_assert(offsetof(ShmHeader, capacity) == 24);
static_assert(offsetof(ShmHeader, write_seq) == 64);
static_assert(offsetof(ShmHeader, active_epoch) == 128);
static_assert(offsetof(ShmHeader, reserved) == 136);

// 第一缓存行只保存提交序号，负载从下一缓存行开始。
template <typename Payload>
struct alignas(kShmSlotAlignment) ShmSlot {
  static_assert(std::is_trivially_copyable_v<Payload>);
  static_assert(alignof(Payload) <= kShmSlotAlignment);

  alignas(kShmSlotAlignment) std::atomic<std::uint64_t> commit_seq{0};
  alignas(kShmSlotAlignment) Payload data;
};

template <typename Payload>
inline constexpr std::size_t kShmSlotSize =
    sizeof(ShmSlot<Payload>);

template <typename Payload>
inline constexpr std::size_t kShmSlotPayloadCapacity =
    sizeof(ShmSlot<Payload>) - kShmCommitBytes;

// 校验后的固定文件布局，负责计算槽位地址和文件总大小。
class ShmJournalLayout final {
 public:
  [[nodiscard]] static std::optional<ShmJournalLayout> Create(
      std::uint64_t slot_size,
      std::uint64_t capacity) noexcept {
    if (slot_size < 2 * kShmCommitBytes ||
        slot_size % kShmSlotAlignment != 0 ||
        capacity == 0 ||
        (capacity & (capacity - 1)) != 0) {
      return std::nullopt;
    }

    constexpr std::uint64_t kMax = std::numeric_limits<std::uint64_t>::max();
    if (capacity > (kMax - kShmHeaderBytes) / slot_size) {
      return std::nullopt;
    }
    return ShmJournalLayout(slot_size, capacity,
                            kShmHeaderBytes + capacity * slot_size);
  }

  [[nodiscard]] constexpr std::uint64_t slot_size() const noexcept {
    return slot_size_;
  }

  [[nodiscard]] constexpr std::uint64_t capacity() const noexcept {
    return capacity_;
  }

  [[nodiscard]] constexpr std::uint64_t total_size() const noexcept {
    return total_size_;
  }

  [[nodiscard]] constexpr std::uint64_t payload_capacity() const noexcept {
    return slot_size_ - kShmCommitBytes;
  }

  // sequence 从 1 开始，槽位按容量取模回绕。
  [[nodiscard]] constexpr std::uint64_t SlotOffset(
      std::uint64_t sequence) const noexcept {
    return kShmHeaderBytes +
           ((sequence - 1) % capacity_) * slot_size_;
  }

 private:
  constexpr ShmJournalLayout(std::uint64_t slot_size,
                             std::uint64_t capacity,
                             std::uint64_t total_size) noexcept
      : slot_size_(slot_size),
        capacity_(capacity),
        total_size_(total_size) {}

  std::uint64_t slot_size_;
  std::uint64_t capacity_;
  std::uint64_t total_size_;
};

}  // namespace event_bus
