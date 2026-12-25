#ifndef TE_IO_URING_OPS_CONTROL_H_
#define TE_IO_URING_OPS_CONTROL_H_

#include <chrono>
#include <cstdint>
#include <type_traits>

#include "te/io_uring/opcodes.h"
#include "te/io_uring/sqe.h"

namespace te::io_uring {

// ABI-compatible 64-bit timespec mirroring Linux `struct __kernel_timespec`
// without exposing <linux/io_uring.h> or <linux/time_types.h> to public
// callers. Exact size, alignment, and field offsets are verified via
// static_assert in src/ops_control.cc.
struct Timespec {
  std::int64_t tv_sec = 0;
  std::int64_t tv_nsec = 0;
};

static_assert(sizeof(Timespec) == 16, "Timespec must be exactly 16 bytes");
static_assert(std::is_standard_layout_v<Timespec>,
              "Timespec must be standard layout");
static_assert(std::is_trivially_copyable_v<Timespec>,
              "Timespec must be trivially copyable");

// Converts a relative duration to `Timespec`, clamping non-positive durations
// to `{0, 0}`.
constexpr Timespec ToTimespec(std::chrono::nanoseconds duration) noexcept {
  const std::int64_t ns = static_cast<std::int64_t>(duration.count());
  if (ns <= 0) {
    return Timespec{0, 0};
  }
  constexpr std::int64_t kNsPerSec = 1000000000LL;
  return Timespec{ns / kNsPerSec, ns % kNsPerSec};
}

// Public, kernel-header-independent timeout flag bits matching Linux
// IORING_TIMEOUT_* / IORING_LINK_TIMEOUT_UPDATE. Exact values are verified via
// static_assert in src/ops_control.cc.
enum class TimeoutFlag : std::uint32_t {
  kNone = 0,
  kAbs = 1U << 0,
  kBootTime = 1U << 2,
  kRealTime = 1U << 3,
  kLinkTimeoutUpdate = 1U << 4,
  kEtimeSuccess = 1U << 5,
};

constexpr std::uint32_t ToTimeoutFlagBits(TimeoutFlag flag) noexcept {
  return static_cast<std::uint32_t>(flag);
}

constexpr TimeoutFlag operator|(TimeoutFlag lhs, TimeoutFlag rhs) noexcept {
  return static_cast<TimeoutFlag>(ToTimeoutFlagBits(lhs) |
                                  ToTimeoutFlagBits(rhs));
}

constexpr TimeoutFlag operator&(TimeoutFlag lhs, TimeoutFlag rhs) noexcept {
  return static_cast<TimeoutFlag>(ToTimeoutFlagBits(lhs) &
                                  ToTimeoutFlagBits(rhs));
}

constexpr TimeoutFlag operator^(TimeoutFlag lhs, TimeoutFlag rhs) noexcept {
  return static_cast<TimeoutFlag>(ToTimeoutFlagBits(lhs) ^
                                  ToTimeoutFlagBits(rhs));
}

constexpr TimeoutFlag operator~(TimeoutFlag flag) noexcept {
  return static_cast<TimeoutFlag>(~ToTimeoutFlagBits(flag));
}

constexpr TimeoutFlag& operator|=(TimeoutFlag& lhs, TimeoutFlag rhs) noexcept {
  lhs = lhs | rhs;
  return lhs;
}

constexpr TimeoutFlag& operator&=(TimeoutFlag& lhs, TimeoutFlag rhs) noexcept {
  lhs = lhs & rhs;
  return lhs;
}

constexpr bool HasTimeoutFlag(std::uint32_t flags, TimeoutFlag flag) noexcept {
  const std::uint32_t bits = ToTimeoutFlagBits(flag);
  return bits != 0 && (flags & bits) == bits;
}

constexpr bool HasTimeoutFlag(TimeoutFlag flags, TimeoutFlag flag) noexcept {
  return HasTimeoutFlag(ToTimeoutFlagBits(flags), flag);
}

// Public, kernel-header-independent async cancel flag bits matching Linux
// IORING_ASYNC_CANCEL_*. Exact values are verified via static_assert in
// src/ops_control.cc.
enum class CancelFlag : std::uint32_t {
  kNone = 0,
  kAll = 1U << 0,
  kFd = 1U << 1,
  kAny = 1U << 2,
  kFdFixed = 1U << 3,
};

constexpr std::uint32_t ToCancelFlagBits(CancelFlag flag) noexcept {
  return static_cast<std::uint32_t>(flag);
}

constexpr CancelFlag operator|(CancelFlag lhs, CancelFlag rhs) noexcept {
  return static_cast<CancelFlag>(ToCancelFlagBits(lhs) |
                                 ToCancelFlagBits(rhs));
}

constexpr CancelFlag operator&(CancelFlag lhs, CancelFlag rhs) noexcept {
  return static_cast<CancelFlag>(ToCancelFlagBits(lhs) &
                                 ToCancelFlagBits(rhs));
}

constexpr CancelFlag operator^(CancelFlag lhs, CancelFlag rhs) noexcept {
  return static_cast<CancelFlag>(ToCancelFlagBits(lhs) ^
                                 ToCancelFlagBits(rhs));
}

constexpr CancelFlag operator~(CancelFlag flag) noexcept {
  return static_cast<CancelFlag>(~ToCancelFlagBits(flag));
}

constexpr CancelFlag& operator|=(CancelFlag& lhs, CancelFlag rhs) noexcept {
  lhs = lhs | rhs;
  return lhs;
}

constexpr CancelFlag& operator&=(CancelFlag& lhs, CancelFlag rhs) noexcept {
  lhs = lhs & rhs;
  return lhs;
}

constexpr bool HasCancelFlag(std::uint32_t flags, CancelFlag flag) noexcept {
  const std::uint32_t bits = ToCancelFlagBits(flag);
  return bits != 0 && (flags & bits) == bits;
}

constexpr bool HasCancelFlag(CancelFlag flags, CancelFlag flag) noexcept {
  return HasCancelFlag(ToCancelFlagBits(flags), flag);
}

// Public, kernel-header-independent IORING_OP_MSG_RING command types stored in
// `sqe->addr` matching Linux IORING_MSG_DATA / IORING_MSG_SEND_FD. Exact
// values are verified via static_assert in src/ops_control.cc.
enum class MsgRingCommand : std::uint64_t {
  kData = 0,
  kSendFd = 1,
};

constexpr std::uint64_t ToMsgRingCommand(MsgRingCommand command) noexcept {
  return static_cast<std::uint64_t>(command);
}

// Public, kernel-header-independent IORING_OP_MSG_RING flag bits stored in
// `sqe->msg_ring_flags` matching Linux IORING_MSG_RING_*. Exact values are
// verified via static_assert in src/ops_control.cc.
enum class MsgRingFlag : std::uint32_t {
  kNone = 0,
  kCqeSkip = 1U << 0,
  kFlagsPass = 1U << 1,
};

constexpr std::uint32_t ToMsgRingFlagBits(MsgRingFlag flag) noexcept {
  return static_cast<std::uint32_t>(flag);
}

constexpr MsgRingFlag operator|(MsgRingFlag lhs, MsgRingFlag rhs) noexcept {
  return static_cast<MsgRingFlag>(ToMsgRingFlagBits(lhs) |
                                  ToMsgRingFlagBits(rhs));
}

constexpr MsgRingFlag operator&(MsgRingFlag lhs, MsgRingFlag rhs) noexcept {
  return static_cast<MsgRingFlag>(ToMsgRingFlagBits(lhs) &
                                  ToMsgRingFlagBits(rhs));
}

constexpr MsgRingFlag operator^(MsgRingFlag lhs, MsgRingFlag rhs) noexcept {
  return static_cast<MsgRingFlag>(ToMsgRingFlagBits(lhs) ^
                                  ToMsgRingFlagBits(rhs));
}

constexpr MsgRingFlag operator~(MsgRingFlag flag) noexcept {
  return static_cast<MsgRingFlag>(~ToMsgRingFlagBits(flag));
}

constexpr MsgRingFlag& operator|=(MsgRingFlag& lhs, MsgRingFlag rhs) noexcept {
  lhs = lhs | rhs;
  return lhs;
}

constexpr MsgRingFlag& operator&=(MsgRingFlag& lhs, MsgRingFlag rhs) noexcept {
  lhs = lhs & rhs;
  return lhs;
}

constexpr bool HasMsgRingFlag(std::uint32_t flags, MsgRingFlag flag) noexcept {
  const std::uint32_t bits = ToMsgRingFlagBits(flag);
  return bits != 0 && (flags & bits) == bits;
}

constexpr bool HasMsgRingFlag(MsgRingFlag flags, MsgRingFlag flag) noexcept {
  return HasMsgRingFlag(ToMsgRingFlagBits(flags), flag);
}

// Prepares an IORING_OP_MSG_RING SQE that posts a CQE to the target ring
// identified by `target_ring_fd` (IORING_MSG_DATA mode):
// - target ring receives CQE.res = `res_value`, CQE.user_data =
//   `target_user_data`.
// - sender ring receives the MSG_RING request's own CQE with
//   CQE.user_data = `user_data`.
//
// `target_ring_fd` MUST remain open until the sender's MSG_RING SQE
// completes. `MsgRingFlag::kFlagsPass` reads the target CQE flags from
// `sqe->file_index` (not parameterized by `PrepMsgRing`, which leaves
// `file_index` as 0). `MsgRingFlag::kCqeSkip` does not apply to
// `IORING_MSG_DATA`.
//
// Callers MUST verify `ring.SupportsOpcode(Opcode::kMsgRing)` (via
// CapabilityProbe / IoUring::SupportsOpcode) before relying on this helper;
// older kernels reject IORING_OP_MSG_RING with -EINVAL.
inline void PrepMsgRing(
    Sqe* sqe, int target_ring_fd, std::uint32_t res_value,
    std::uint64_t target_user_data, std::uint32_t flags = 0,
    std::uint64_t user_data = 0) noexcept {
  if (sqe == nullptr) {
    return;
  }
  SqeBuilder(sqe)
      .SetOpcode(Opcode::kMsgRing)
      .SetFd(target_ring_fd)
      .SetAddr(ToMsgRingCommand(MsgRingCommand::kData))
      .SetLen(res_value)
      .SetOffset(target_user_data)
      .SetUserData(user_data);
  sqe->msg_ring_flags = flags;
}

// Async timeout and cancel control SQE preparation helpers.
//
// Common contracts:
// - `sqe == nullptr` is safely ignored (no-op).
// - All helpers zero-initialize `*sqe` via `SqeBuilder` so reused SQ slots
//   never retain stale bytes.
// - Timespec lifetime: `ts` MUST remain alive and unmodified until the SQE is
//   consumed/submitted (for `PrepTimeout` and `PrepLinkTimeout`, callers SHOULD
//   keep `*ts` alive until the corresponding CQE is reaped for full safety).
// - CRITICAL canceled-request buffer lifetime: submitting a cancel (`PrepCancel`
//   or `PrepCancelFd`) or reaping the `ASYNC_CANCEL` CQE does NOT guarantee the
//   kernel has stopped accessing the target request's buffers. A canceled
//   request's buffer MUST NOT be freed or reused until the **original request's
//   own CQE** is reaped.

// Prepares an IORING_OP_TIMEOUT SQE.
// `count` specifies the completion threshold (0 fires on timeout alone).
inline void PrepTimeout(
    Sqe* sqe, const Timespec* ts, std::uint32_t count = 0,
    std::uint32_t flags = ToTimeoutFlagBits(TimeoutFlag::kNone),
    std::uint64_t user_data = 0) noexcept {
  if (sqe == nullptr) {
    return;
  }
  SqeBuilder(sqe)
      .SetOpcode(Opcode::kTimeout)
      .SetFd(-1)
      .SetAddr(ts)
      .SetLen(1)
      .SetOffset(count)
      .SetUserData(user_data);
  sqe->timeout_flags = flags;
}

// Prepares an IORING_OP_TIMEOUT_REMOVE SQE targeting an active timeout by its
// `target_user_data`.
inline void PrepTimeoutRemove(
    Sqe* sqe, std::uint64_t target_user_data,
    std::uint32_t flags = ToTimeoutFlagBits(TimeoutFlag::kNone),
    std::uint64_t user_data = 0) noexcept {
  if (sqe == nullptr) {
    return;
  }
  SqeBuilder(sqe)
      .SetOpcode(Opcode::kTimeoutRemove)
      .SetFd(-1)
      .SetAddr(target_user_data)
      .SetUserData(user_data);
  sqe->timeout_flags = flags;
}

// Prepares an IORING_OP_LINK_TIMEOUT SQE to bound the preceding linked SQE
// (`SqeFlag::kIoLink`).
inline void PrepLinkTimeout(
    Sqe* sqe, const Timespec* ts,
    std::uint32_t flags = ToTimeoutFlagBits(TimeoutFlag::kNone),
    std::uint64_t user_data = 0) noexcept {
  if (sqe == nullptr) {
    return;
  }
  SqeBuilder(sqe)
      .SetOpcode(Opcode::kLinkTimeout)
      .SetFd(-1)
      .SetAddr(ts)
      .SetLen(1)
      .SetUserData(user_data);
  sqe->timeout_flags = flags;
}

// Prepares an IORING_OP_ASYNC_CANCEL SQE matching `target_user_data`.
//
// CRITICAL: Wait for the original request's own CQE before freeing or reusing
// its buffers; receiving this cancel op's CQE alone is NOT sufficient.
inline void PrepCancel(
    Sqe* sqe, std::uint64_t target_user_data,
    std::uint32_t flags = ToCancelFlagBits(CancelFlag::kNone),
    std::uint64_t user_data = 0) noexcept {
  if (sqe == nullptr) {
    return;
  }
  SqeBuilder(sqe)
      .SetOpcode(Opcode::kAsyncCancel)
      .SetFd(-1)
      .SetAddr(target_user_data)
      .SetUserData(user_data);
  sqe->cancel_flags = flags;
}

// Prepares an IORING_OP_ASYNC_CANCEL SQE matching requests associated with `fd`.
// Automatically ORs `CancelFlag::kFd` into `cancel_flags` and sets
// `sqe->addr = 0`. Pass `CancelFlag::kFdFixed` in `flags` when `fd` is a
// registered fixed file slot index.
//
// CRITICAL: Wait for each original request's own CQE before freeing or reusing
// its buffers; receiving this cancel op's CQE alone is NOT sufficient.
inline void PrepCancelFd(
    Sqe* sqe, int fd,
    std::uint32_t flags = ToCancelFlagBits(CancelFlag::kNone),
    std::uint64_t user_data = 0) noexcept {
  if (sqe == nullptr) {
    return;
  }
  SqeBuilder(sqe)
      .SetOpcode(Opcode::kAsyncCancel)
      .SetFd(fd)
      .SetAddr(static_cast<std::uint64_t>(0))
      .SetUserData(user_data);
  sqe->cancel_flags = flags | ToCancelFlagBits(CancelFlag::kFd);
}

// Returns true for normal async-cancel race outcomes:
// - `-ENOENT`: target request was not found (e.g. already completed).
// - `-EALREADY`: target request is already in the process of being canceled.
bool IsBenignCancelResult(std::int32_t cqe_res) noexcept;

}  // namespace te::io_uring

#endif  // TE_IO_URING_OPS_CONTROL_H_