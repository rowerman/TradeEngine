#ifndef TE_IO_URING_SQE_H_
#define TE_IO_URING_SQE_H_

#include <cassert>
#include <cstdint>
#include <cstring>
#include <type_traits>

#include "te/io_uring/opcodes.h"

namespace te::io_uring {

// ABI-compatible 64-byte submission queue entry mirroring Linux
// `struct io_uring_sqe` without exposing <linux/io_uring.h> to public callers.
// Exact layout, size, alignment, and field offsets are verified via
// static_assert in src/sqe.cc.
struct Sqe {
  std::uint8_t opcode;
  std::uint8_t flags;
  std::uint16_t ioprio;
  std::int32_t fd;
  union {
    std::uint64_t off;
    std::uint64_t addr2;
  };
  union {
    std::uint64_t addr;
    std::uint64_t splice_off_in;
  };
  std::uint32_t len;
  union {
    std::uint32_t rw_flags;
    std::uint32_t fsync_flags;
    std::uint32_t poll32_events;
    std::uint32_t msg_flags;
    std::uint32_t timeout_flags;
    std::uint32_t accept_flags;
    std::uint32_t cancel_flags;
    std::uint32_t open_flags;
    std::uint32_t statx_flags;
    std::uint32_t fadvise_advice;
    std::uint32_t splice_flags;
    std::uint32_t msg_ring_flags;
    std::uint32_t op_flags;
  };
  std::uint64_t user_data;
  union {
    std::uint16_t buf_index;
    std::uint16_t buf_group;
  };
  std::uint16_t personality;
  union {
    std::int32_t splice_fd_in;
    std::uint32_t file_index;
    std::uint32_t optlen;
  };
  union {
    std::uint64_t addr3;
    std::uint64_t optval;
  };
  std::uint64_t pad2;
};

static_assert(sizeof(Sqe) == 64, "Sqe must be exactly 64 bytes");
static_assert(std::is_standard_layout_v<Sqe>, "Sqe must be standard layout");
static_assert(std::is_trivially_copyable_v<Sqe>,
              "Sqe must be trivially copyable");

// Public, kernel-header-independent SQE flag bits matching Linux IOSQE_*.
// Exact values are verified via static_assert in src/sqe.cc.
enum class SqeFlag : std::uint8_t {
  kNone = 0,
  kFixedFile = 1U << 0,
  kIoDrain = 1U << 1,
  kIoLink = 1U << 2,
  kIoHardlink = 1U << 3,
  kAsync = 1U << 4,
  kBufferSelect = 1U << 5,
  kCqeSkipSuccess = 1U << 6,
};

constexpr std::uint8_t ToSqeFlagBits(SqeFlag flag) noexcept {
  return static_cast<std::uint8_t>(flag);
}

constexpr SqeFlag operator|(SqeFlag lhs, SqeFlag rhs) noexcept {
  return static_cast<SqeFlag>(ToSqeFlagBits(lhs) | ToSqeFlagBits(rhs));
}

constexpr SqeFlag operator&(SqeFlag lhs, SqeFlag rhs) noexcept {
  return static_cast<SqeFlag>(ToSqeFlagBits(lhs) & ToSqeFlagBits(rhs));
}

constexpr SqeFlag operator^(SqeFlag lhs, SqeFlag rhs) noexcept {
  return static_cast<SqeFlag>(ToSqeFlagBits(lhs) ^ ToSqeFlagBits(rhs));
}

constexpr SqeFlag operator~(SqeFlag flag) noexcept {
  return static_cast<SqeFlag>(~ToSqeFlagBits(flag));
}

constexpr SqeFlag& operator|=(SqeFlag& lhs, SqeFlag rhs) noexcept {
  lhs = lhs | rhs;
  return lhs;
}

constexpr SqeFlag& operator&=(SqeFlag& lhs, SqeFlag rhs) noexcept {
  lhs = lhs & rhs;
  return lhs;
}

constexpr bool HasSqeFlag(std::uint8_t flags, SqeFlag flag) noexcept {
  const std::uint8_t bits = ToSqeFlagBits(flag);
  return bits != 0 && (flags & bits) == bits;
}

constexpr bool HasSqeFlag(SqeFlag flags, SqeFlag flag) noexcept {
  return HasSqeFlag(ToSqeFlagBits(flags), flag);
}

// 64-bit user_data encoding: slot | (static_cast<uint64_t>(generation) << 32).
// Avoids storing raw object pointers in user_data so stale CQEs can be safely
// filtered out after slot reuse.
struct UserDataKey {
  std::uint32_t slot = 0;
  std::uint32_t generation = 0;

  constexpr bool operator==(const UserDataKey& other) const noexcept {
    return slot == other.slot && generation == other.generation;
  }

  constexpr bool operator!=(const UserDataKey& other) const noexcept {
    return !(*this == other);
  }
};

constexpr std::uint64_t PackUserData(std::uint32_t slot,
                                     std::uint32_t generation) noexcept {
  return static_cast<std::uint64_t>(slot) |
         (static_cast<std::uint64_t>(generation) << 32);
}

constexpr std::uint64_t PackUserData(UserDataKey key) noexcept {
  return PackUserData(key.slot, key.generation);
}

constexpr std::uint32_t UnpackUserDataSlot(std::uint64_t user_data) noexcept {
  return static_cast<std::uint32_t>(user_data & 0xFFFFFFFFULL);
}

constexpr std::uint32_t UnpackUserDataGeneration(
    std::uint64_t user_data) noexcept {
  return static_cast<std::uint32_t>(user_data >> 32);
}

constexpr UserDataKey UnpackUserData(std::uint64_t user_data) noexcept {
  return UserDataKey{UnpackUserDataSlot(user_data),
                     UnpackUserDataGeneration(user_data)};
}

// Fluent builder that zeroes the entire 64-byte SQE slot before populating
// fields so reused SQ slots never retain stale bytes.
class SqeBuilder {
 public:
  explicit SqeBuilder(Sqe* sqe) noexcept : sqe_(sqe) {
    assert(sqe_ != nullptr);
    Reset();
  }

  SqeBuilder& Reset() noexcept {
    assert(sqe_ != nullptr);
    std::memset(sqe_, 0, sizeof(Sqe));
    return *this;
  }

  // Translates public Opcode to kernel IORING_OP_* via src/sqe.cc.
  SqeBuilder& SetOpcode(Opcode op) noexcept;

  SqeBuilder& SetFlags(std::uint8_t flags) noexcept {
    sqe_->flags = flags;
    return *this;
  }

  SqeBuilder& SetFlags(SqeFlag flags) noexcept {
    sqe_->flags = ToSqeFlagBits(flags);
    return *this;
  }

  SqeBuilder& AddFlag(SqeFlag flag) noexcept {
    sqe_->flags |= ToSqeFlagBits(flag);
    return *this;
  }

  SqeBuilder& ClearFlag(SqeFlag flag) noexcept {
    sqe_->flags &= static_cast<std::uint8_t>(~ToSqeFlagBits(flag));
    return *this;
  }

  SqeBuilder& SetFlag(SqeFlag flag, bool enabled) noexcept {
    return enabled ? AddFlag(flag) : ClearFlag(flag);
  }

  SqeBuilder& SetFixedFile(bool enabled = true) noexcept {
    return SetFlag(SqeFlag::kFixedFile, enabled);
  }

  SqeBuilder& SetIoDrain(bool enabled = true) noexcept {
    return SetFlag(SqeFlag::kIoDrain, enabled);
  }

  SqeBuilder& SetLink(bool enabled = true) noexcept {
    return SetFlag(SqeFlag::kIoLink, enabled);
  }

  SqeBuilder& SetHardlink(bool enabled = true) noexcept {
    return SetFlag(SqeFlag::kIoHardlink, enabled);
  }

  SqeBuilder& SetAsync(bool enabled = true) noexcept {
    return SetFlag(SqeFlag::kAsync, enabled);
  }

  SqeBuilder& SetBufferSelect(bool enabled = true) noexcept {
    return SetFlag(SqeFlag::kBufferSelect, enabled);
  }

  SqeBuilder& SetCqeSkipSuccess(bool enabled = true) noexcept {
    return SetFlag(SqeFlag::kCqeSkipSuccess, enabled);
  }

  SqeBuilder& SetIoprio(std::uint16_t ioprio) noexcept {
    sqe_->ioprio = ioprio;
    return *this;
  }

  SqeBuilder& SetFd(std::int32_t fd) noexcept {
    sqe_->fd = fd;
    return *this;
  }

  SqeBuilder& SetOffset(std::uint64_t off) noexcept {
    sqe_->off = off;
    return *this;
  }

  SqeBuilder& SetAddr2(std::uint64_t addr2) noexcept {
    sqe_->addr2 = addr2;
    return *this;
  }

  SqeBuilder& SetAddr(std::uint64_t addr) noexcept {
    sqe_->addr = addr;
    return *this;
  }

  SqeBuilder& SetAddr(const void* addr) noexcept {
    sqe_->addr = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(addr));
    return *this;
  }

  SqeBuilder& SetSpliceOffIn(std::uint64_t off) noexcept {
    sqe_->splice_off_in = off;
    return *this;
  }

  SqeBuilder& SetLen(std::uint32_t len) noexcept {
    sqe_->len = len;
    return *this;
  }

  SqeBuilder& SetRwFlags(std::uint32_t rw_flags) noexcept {
    sqe_->rw_flags = rw_flags;
    return *this;
  }

  SqeBuilder& SetOpFlags(std::uint32_t op_flags) noexcept {
    sqe_->op_flags = op_flags;
    return *this;
  }

  SqeBuilder& SetUserData(std::uint64_t user_data) noexcept {
    sqe_->user_data = user_data;
    return *this;
  }

  SqeBuilder& SetUserData(std::uint32_t slot,
                          std::uint32_t generation) noexcept {
    sqe_->user_data = PackUserData(slot, generation);
    return *this;
  }

  SqeBuilder& SetUserData(UserDataKey key) noexcept {
    sqe_->user_data = PackUserData(key);
    return *this;
  }

  SqeBuilder& SetBufIndex(std::uint16_t buf_index) noexcept {
    sqe_->buf_index = buf_index;
    return *this;
  }

  SqeBuilder& SetBufGroup(std::uint16_t buf_group) noexcept {
    sqe_->buf_group = buf_group;
    return *this;
  }

  SqeBuilder& SetPersonality(std::uint16_t personality) noexcept {
    sqe_->personality = personality;
    return *this;
  }

  SqeBuilder& SetFileIndex(std::uint32_t file_index) noexcept {
    sqe_->file_index = file_index;
    return *this;
  }

  SqeBuilder& SetSpliceFdIn(std::int32_t splice_fd_in) noexcept {
    sqe_->splice_fd_in = splice_fd_in;
    return *this;
  }

  SqeBuilder& SetOptlen(std::uint32_t optlen) noexcept {
    sqe_->optlen = optlen;
    return *this;
  }

  SqeBuilder& SetAddr3(std::uint64_t addr3) noexcept {
    sqe_->addr3 = addr3;
    return *this;
  }

  SqeBuilder& SetOptval(std::uint64_t optval) noexcept {
    sqe_->optval = optval;
    return *this;
  }

  Sqe* get() const noexcept { return sqe_; }
  Sqe* Build() const noexcept { return sqe_; }

 private:
  Sqe* sqe_;
};

// Convenience helper that zeroes `*sqe` and prepares a NOP operation.
inline void PrepNop(Sqe* sqe, std::uint64_t user_data = 0) noexcept {
  SqeBuilder(sqe).SetOpcode(Opcode::kNop).SetUserData(user_data);
}

}  // namespace te::io_uring

#endif  // TE_IO_URING_SQE_H_
