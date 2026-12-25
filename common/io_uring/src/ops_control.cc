#include "te/io_uring/ops_control.h"

#include <linux/io_uring.h>

#include <cerrno>
#include <cstddef>
#include <utility>

namespace te::io_uring {

// Verify exact ABI compatibility between te::io_uring::Timespec and Linux
// struct __kernel_timespec.
static_assert(sizeof(Timespec) == sizeof(struct __kernel_timespec),
              "Timespec size must match struct __kernel_timespec");
static_assert(alignof(Timespec) == alignof(struct __kernel_timespec),
              "Timespec alignment must match struct __kernel_timespec");
static_assert(offsetof(Timespec, tv_sec) ==
                  offsetof(struct __kernel_timespec, tv_sec),
              "Timespec::tv_sec offset must match __kernel_timespec::tv_sec");
static_assert(offsetof(Timespec, tv_nsec) ==
                  offsetof(struct __kernel_timespec, tv_nsec),
              "Timespec::tv_nsec offset must match __kernel_timespec::tv_nsec");
static_assert(sizeof(Timespec::tv_sec) ==
                  sizeof(decltype(std::declval<struct __kernel_timespec>().tv_sec)),
              "Timespec::tv_sec size must match __kernel_timespec::tv_sec");
static_assert(sizeof(Timespec::tv_nsec) ==
                  sizeof(decltype(std::declval<struct __kernel_timespec>().tv_nsec)),
              "Timespec::tv_nsec size must match __kernel_timespec::tv_nsec");

// Verify every public TimeoutFlag value matches <linux/io_uring.h>.
static_assert(ToTimeoutFlagBits(TimeoutFlag::kAbs) == IORING_TIMEOUT_ABS,
              "TimeoutFlag::kAbs must match IORING_TIMEOUT_ABS");
static_assert(ToTimeoutFlagBits(TimeoutFlag::kBootTime) ==
                  IORING_TIMEOUT_BOOTTIME,
              "TimeoutFlag::kBootTime must match IORING_TIMEOUT_BOOTTIME");
static_assert(ToTimeoutFlagBits(TimeoutFlag::kRealTime) ==
                  IORING_TIMEOUT_REALTIME,
              "TimeoutFlag::kRealTime must match IORING_TIMEOUT_REALTIME");
#ifdef IORING_LINK_TIMEOUT_UPDATE
static_assert(ToTimeoutFlagBits(TimeoutFlag::kLinkTimeoutUpdate) ==
                  IORING_LINK_TIMEOUT_UPDATE,
              "TimeoutFlag::kLinkTimeoutUpdate must match "
              "IORING_LINK_TIMEOUT_UPDATE");
#endif
#ifdef IORING_TIMEOUT_ETIME_SUCCESS
static_assert(ToTimeoutFlagBits(TimeoutFlag::kEtimeSuccess) ==
                  IORING_TIMEOUT_ETIME_SUCCESS,
              "TimeoutFlag::kEtimeSuccess must match "
              "IORING_TIMEOUT_ETIME_SUCCESS");
#endif

// Verify every public CancelFlag value matches <linux/io_uring.h>.
static_assert(ToCancelFlagBits(CancelFlag::kAll) == IORING_ASYNC_CANCEL_ALL,
              "CancelFlag::kAll must match IORING_ASYNC_CANCEL_ALL");
static_assert(ToCancelFlagBits(CancelFlag::kFd) == IORING_ASYNC_CANCEL_FD,
              "CancelFlag::kFd must match IORING_ASYNC_CANCEL_FD");
static_assert(ToCancelFlagBits(CancelFlag::kAny) == IORING_ASYNC_CANCEL_ANY,
              "CancelFlag::kAny must match IORING_ASYNC_CANCEL_ANY");
static_assert(ToCancelFlagBits(CancelFlag::kFdFixed) ==
                  IORING_ASYNC_CANCEL_FD_FIXED,
              "CancelFlag::kFdFixed must match IORING_ASYNC_CANCEL_FD_FIXED");

// Verify Sqe::msg_ring_flags offset and size match struct io_uring_sqe.
static_assert(offsetof(Sqe, msg_ring_flags) ==
                  offsetof(struct io_uring_sqe, msg_ring_flags),
              "Sqe::msg_ring_flags offset must match "
              "io_uring_sqe::msg_ring_flags");
static_assert(
    sizeof(decltype(std::declval<Sqe>().msg_ring_flags)) ==
        sizeof(decltype(std::declval<struct io_uring_sqe>().msg_ring_flags)),
    "Sqe::msg_ring_flags size must match io_uring_sqe::msg_ring_flags");

// Verify every public MsgRingCommand value matches <linux/io_uring.h>.
static_assert(ToMsgRingCommand(MsgRingCommand::kData) == IORING_MSG_DATA,
              "MsgRingCommand::kData must match IORING_MSG_DATA");
static_assert(ToMsgRingCommand(MsgRingCommand::kSendFd) == IORING_MSG_SEND_FD,
              "MsgRingCommand::kSendFd must match IORING_MSG_SEND_FD");

// Verify every public MsgRingFlag value matches <linux/io_uring.h>.
#ifdef IORING_MSG_RING_CQE_SKIP
static_assert(ToMsgRingFlagBits(MsgRingFlag::kCqeSkip) ==
                  IORING_MSG_RING_CQE_SKIP,
              "MsgRingFlag::kCqeSkip must match IORING_MSG_RING_CQE_SKIP");
#endif
#ifdef IORING_MSG_RING_FLAGS_PASS
static_assert(ToMsgRingFlagBits(MsgRingFlag::kFlagsPass) ==
                  IORING_MSG_RING_FLAGS_PASS,
              "MsgRingFlag::kFlagsPass must match IORING_MSG_RING_FLAGS_PASS");
#endif

bool IsBenignCancelResult(std::int32_t cqe_res) noexcept {
  return cqe_res == -ENOENT || cqe_res == -EALREADY;
}

}  // namespace te::io_uring