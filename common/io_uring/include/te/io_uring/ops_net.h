#ifndef TE_IO_URING_OPS_NET_H_
#define TE_IO_URING_OPS_NET_H_

#include <cstdint>

#include "te/io_uring/opcodes.h"
#include "te/io_uring/sqe.h"

struct sockaddr;

namespace te::io_uring {

// Public, kernel-header-independent poll event bits matching Linux
// POLLIN / POLLOUT / POLLERR / POLLHUP / POLLRDHUP / POLLPRI. Exact values are
// verified via static_assert in src/ops_net.cc.
enum class PollEvent : std::uint32_t {
  kNone = 0,
  kIn = 1U << 0,
  kOut = 1U << 2,
  kErr = 1U << 3,
  kHup = 1U << 4,
  kPri = 1U << 1,
  kRdhup = 1U << 13,
};

constexpr std::uint32_t ToPollEventBits(PollEvent event) noexcept {
  return static_cast<std::uint32_t>(event);
}

constexpr PollEvent operator|(PollEvent lhs, PollEvent rhs) noexcept {
  return static_cast<PollEvent>(ToPollEventBits(lhs) |
                                ToPollEventBits(rhs));
}

constexpr PollEvent operator&(PollEvent lhs, PollEvent rhs) noexcept {
  return static_cast<PollEvent>(ToPollEventBits(lhs) &
                                ToPollEventBits(rhs));
}

constexpr PollEvent operator^(PollEvent lhs, PollEvent rhs) noexcept {
  return static_cast<PollEvent>(ToPollEventBits(lhs) ^
                                ToPollEventBits(rhs));
}

constexpr PollEvent operator~(PollEvent event) noexcept {
  return static_cast<PollEvent>(~ToPollEventBits(event));
}

constexpr PollEvent& operator|=(PollEvent& lhs, PollEvent rhs) noexcept {
  lhs = lhs | rhs;
  return lhs;
}

constexpr PollEvent& operator&=(PollEvent& lhs, PollEvent rhs) noexcept {
  lhs = lhs & rhs;
  return lhs;
}

constexpr bool HasPollEvent(std::uint32_t events, PollEvent event) noexcept {
  const std::uint32_t bits = ToPollEventBits(event);
  return bits != 0 && (events & bits) == bits;
}

constexpr bool HasPollEvent(PollEvent events, PollEvent event) noexcept {
  return HasPollEvent(ToPollEventBits(events), event);
}

// Public, kernel-header-independent SQE `len` bits for IORING_OP_POLL_ADD
// matching Linux IORING_POLL_ADD_MULTI (verified via static_assert in
// src/ops_net.cc). Note that Linux UAPI has no IORING_OP_POLL_MULTISHOT
// opcode; multishot poll is IORING_OP_POLL_ADD with these `sqe->len` bits.
enum class PollAddFlag : std::uint32_t {
  kNone = 0,
  kMulti = 1U << 0,
};

constexpr std::uint32_t ToPollAddFlagBits(PollAddFlag flag) noexcept {
  return static_cast<std::uint32_t>(flag);
}

inline constexpr std::uint32_t kPollAddMulti =
    ToPollAddFlagBits(PollAddFlag::kMulti);

// Public, kernel-header-independent SQE `ioprio` bits for IORING_OP_ACCEPT
// matching Linux IORING_ACCEPT_MULTISHOT (verified via static_assert in
// src/ops_net.cc).
enum class AcceptIoprioFlag : std::uint16_t {
  kNone = 0,
  kMultishot = 1U << 0,
};

constexpr std::uint16_t ToAcceptIoprioBits(AcceptIoprioFlag flag) noexcept {
  return static_cast<std::uint16_t>(flag);
}

inline constexpr std::uint16_t kAcceptMultishot =
    ToAcceptIoprioBits(AcceptIoprioFlag::kMultishot);

// Network async I/O SQE preparation helpers.
//
// Common contracts:
// - `sqe == nullptr` is safely ignored (no-op).
// - All helpers zero-initialize `*sqe` via `SqeBuilder` so reused SQ slots
//   never retain stale bytes.
// - Lifetime: `addr`/`addrlen` (Accept/Connect) and `buf` (Send/Recv) MUST
//   remain valid and unmodified until the corresponding CQE is reaped.
// - Result convention: CQE `res` is >= 0 on success (byte count for
//   Send/Recv, accepted fd for Accept, 0 for Close/Connect) or `-errno` on
//   failure. Use the classification helpers below for common network errors:
//   - `-EAGAIN`/`-EWOULDBLOCK`/`-EINTR`: transient, retry later.
//   - `-ECONNRESET`/`-EPIPE`/`-ECONNABORTED`/`-ENOTCONN`/`-ESHUTDOWN`
//     (and `-EPROTO`): peer disconnected or connection broken; tear down.
// - Layering flags: optional SQE flags (e.g. `SqeFlag::kIoLink`,
//   `SqeFlag::kFixedFile`) may be applied to `*sqe` after any `Prep*` helper.
// - Multishot lifetime: for `PrepMultishotAccept` and
//   `PrepMultishotPollAdd`, a single SQE produces multiple CQEs. Each CQE
//   except the final one has `CqeView::HasMore() == true`. Callers MUST keep
//   the request context (listener fd/options for accept, polled fd/events for
//   poll) alive and unchanged until a CQE with `CqeView::HasMore() == false`
//   is reaped, which happens on a fatal error, on `-ECANCELED` after
//   cancellation (`PrepCancel` / `PrepPollRemove`), or when the kernel stops
//   the multishot request.

// Prepares an IORING_OP_ACCEPT SQE.
// `addr` may be null (peer address not captured); when `addr == nullptr`,
// `addrlen` should also be `nullptr`. Otherwise `addrlen` points to the in/out
// length and is passed in `sqe->off` (matching Linux io_uring ABI).
inline void PrepAccept(Sqe* sqe, int fd, struct sockaddr* addr,
                       std::uint32_t* addrlen, std::uint32_t accept_flags = 0,
                       std::uint64_t user_data = 0) noexcept {
  if (sqe == nullptr) {
    return;
  }
  SqeBuilder(sqe)
      .SetOpcode(Opcode::kAccept)
      .SetFd(fd)
      .SetAddr(static_cast<const void*>(addr))
      .SetOffset(static_cast<std::uint64_t>(
          reinterpret_cast<std::uintptr_t>(addrlen)))
      .SetUserData(user_data);
  sqe->accept_flags = accept_flags;
}

// Prepares an IORING_OP_ACCEPT SQE with IORING_ACCEPT_MULTISHOT set in
// `sqe->ioprio` (see `kAcceptMultishot`).
//
// The kernel rejects multishot accept with non-null `addr`/`addrlen` with
// `-EINVAL`, so this helper intentionally takes no address parameters and
// leaves `sqe->addr`, `sqe->off`, and `sqe->len` at zero. `accept_flags` is
// still written to `sqe->accept_flags` (e.g. SOCK_CLOEXEC / SOCK_NONBLOCK).
//
// Lifetime contract: one SQE accepts many connections. Keep the listener fd
// (and this SQE's user_data context) alive until a CQE with
// `CqeView::HasMore() == false` is reaped. That final CQE reports
// `-ECANCELED` (after `PrepCancel()`) or a fatal error. To stop accepting,
// submit `PrepCancel()` targeting the same user_data and reap the final CQE.
inline void PrepMultishotAccept(Sqe* sqe, int fd,
                                std::uint32_t accept_flags = 0,
                                std::uint64_t user_data = 0) noexcept {
  if (sqe == nullptr) {
    return;
  }
  SqeBuilder(sqe)
      .SetOpcode(Opcode::kAccept)
      .SetFd(fd)
      .SetIoprio(ToAcceptIoprioBits(AcceptIoprioFlag::kMultishot))
      .SetUserData(user_data);
  sqe->accept_flags = accept_flags;
}

// Prepares an IORING_OP_CONNECT SQE.
// `addrlen` is stored by value in `sqe->off` (matching Linux io_uring ABI).
inline void PrepConnect(Sqe* sqe, int fd, const struct sockaddr* addr,
                        std::uint32_t addrlen,
                        std::uint64_t user_data = 0) noexcept {
  if (sqe == nullptr) {
    return;
  }
  SqeBuilder(sqe)
      .SetOpcode(Opcode::kConnect)
      .SetFd(fd)
      .SetAddr(static_cast<const void*>(addr))
      .SetOffset(static_cast<std::uint64_t>(addrlen))
      .SetUserData(user_data);
}

// Prepares an IORING_OP_SEND SQE. `msg_flags` is written to `sqe->msg_flags`
// (e.g. MSG_NOSIGNAL); pass 0 for default socket behavior.
inline void PrepSend(Sqe* sqe, int fd, const void* buf, std::uint32_t len,
                     std::uint32_t msg_flags = 0,
                     std::uint64_t user_data = 0) noexcept {
  if (sqe == nullptr) {
    return;
  }
  SqeBuilder(sqe)
      .SetOpcode(Opcode::kSend)
      .SetFd(fd)
      .SetAddr(buf)
      .SetLen(len)
      .SetUserData(user_data);
  sqe->msg_flags = msg_flags;
}

// Prepares an IORING_OP_RECV SQE. `msg_flags` is written to `sqe->msg_flags`;
// pass 0 for default socket behavior. A CQE `res == 0` indicates orderly peer
// shutdown / EOF (e.g. after `shutdown(fd, SHUT_WR)`).
inline void PrepRecv(Sqe* sqe, int fd, void* buf, std::uint32_t len,
                     std::uint32_t msg_flags = 0,
                     std::uint64_t user_data = 0) noexcept {
  if (sqe == nullptr) {
    return;
  }
  SqeBuilder(sqe)
      .SetOpcode(Opcode::kRecv)
      .SetFd(fd)
      .SetAddr(buf)
      .SetLen(len)
      .SetUserData(user_data);
  sqe->msg_flags = msg_flags;
}

// Prepares an IORING_OP_CLOSE SQE for a regular OS file descriptor.
// For a registered fixed-file slot (a "direct descriptor"), use
// `PrepCloseDirect()` from fixed_files.h instead.
inline void PrepClose(Sqe* sqe, int fd, std::uint64_t user_data = 0) noexcept {
  if (sqe == nullptr) {
    return;
  }
  SqeBuilder(sqe).SetOpcode(Opcode::kClose).SetFd(fd).SetUserData(user_data);
}

// Prepares a one-shot IORING_OP_POLL_ADD SQE.
//
// `events` is a host-native poll(2) mask. Callers always pass a host-native
// mask and MUST NOT pre-swap bytes. The kernel's poll32_events field is
// documented as "word-reversed for BE", so on big-endian hosts the two 16-bit
// half-words are swapped internally here (a no-op on little-endian), matching
// Linux `swahw32` / liburing `__io_uring_prep_poll_mask`. `sqe->len` is left
// at 0 for one-shot polling (use `PrepMultishotPollAdd()` for multishot).
inline void PrepPollAdd(Sqe* sqe, int fd, std::uint32_t events,
                        std::uint64_t user_data = 0) noexcept {
  if (sqe == nullptr) {
    return;
  }
  SqeBuilder(sqe)
      .SetOpcode(Opcode::kPollAdd)
      .SetFd(fd)
      .SetLen(0)
      .SetUserData(user_data);
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
  events = (events >> 16) | (events << 16);
#endif
  sqe->poll32_events = events;
}

// Prepares a multishot IORING_OP_POLL_ADD SQE.
//
// Linux UAPI has no IORING_OP_POLL_MULTISHOT opcode; multishot is requested by
// setting `sqe->len |= IORING_POLL_ADD_MULTI` on IORING_OP_POLL_ADD. `events`
// uses the same host-native poll(2) mask and BE half-word swap as
// `PrepPollAdd` (callers MUST NOT pre-swap bytes). `sqe->len` is set to
// `PollAddFlag::kMulti`.
//
// Lifetime contract: one SQE produces repeated readiness CQEs while
// `CqeView::HasMore() == true`. Keep the polled fd alive and unmodified until
// a CQE with `CqeView::HasMore() == false` is reaped. That final CQE reports
// `-ECANCELED` (after cancel) or a fatal error. Cancel with `PrepCancel()` or
// `PrepPollRemove()` targeting the same user_data and reap the final CQE.
inline void PrepMultishotPollAdd(Sqe* sqe, int fd, std::uint32_t events,
                                 std::uint64_t user_data = 0) noexcept {
  if (sqe == nullptr) {
    return;
  }
  SqeBuilder(sqe)
      .SetOpcode(Opcode::kPollAdd)
      .SetFd(fd)
      .SetLen(ToPollAddFlagBits(PollAddFlag::kMulti))
      .SetUserData(user_data);
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
  events = (events >> 16) | (events << 16);
#endif
  sqe->poll32_events = events;
}

// Prepares an IORING_OP_POLL_REMOVE SQE targeting a pending poll request by
// its `target_user_data`. `sqe->addr` holds the target user_data and
// `sqe->fd` is set to -1. Normal races can yield `-ENOENT` (request already
// completed or never found) or `-EALREADY` (poll already signaled) on the
// remove CQE; when the removal succeeds, the removed poll completes with
// `-ECANCELED`.
inline void PrepPollRemove(Sqe* sqe, std::uint64_t target_user_data,
                           std::uint64_t user_data = 0) noexcept {
  if (sqe == nullptr) {
    return;
  }
  SqeBuilder(sqe)
      .SetOpcode(Opcode::kPollRemove)
      .SetFd(-1)
      .SetAddr(target_user_data)
      .SetUserData(user_data);
}

// Returns true if `cqe_res` is a transient, retryable network result:
// `-EAGAIN`, `-EWOULDBLOCK` (if distinct), or `-EINTR`.
bool IsTransientNetError(std::int32_t cqe_res) noexcept;

// Returns true if `cqe_res` indicates the peer disconnected or the connection
// was broken: `-ECONNRESET`, `-EPIPE`, `-ECONNABORTED`, `-ENOTCONN`,
// `-ESHUTDOWN`, or `-EPROTO`.
bool IsDisconnectNetError(std::int32_t cqe_res) noexcept;

}  // namespace te::io_uring

#endif  // TE_IO_URING_OPS_NET_H_
