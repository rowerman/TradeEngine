#include "te/io_uring/ops_net.h"

#include <linux/io_uring.h>
#include <poll.h>
#include <sys/socket.h>

#include <cerrno>
#include <cstddef>
#include <type_traits>
#include <utility>

namespace te::io_uring {

// Verify every public PollEvent value matches <poll.h>.
static_assert(ToPollEventBits(PollEvent::kIn) == POLLIN,
              "PollEvent::kIn must match POLLIN");
static_assert(ToPollEventBits(PollEvent::kPri) == POLLPRI,
              "PollEvent::kPri must match POLLPRI");
static_assert(ToPollEventBits(PollEvent::kOut) == POLLOUT,
              "PollEvent::kOut must match POLLOUT");
static_assert(ToPollEventBits(PollEvent::kErr) == POLLERR,
              "PollEvent::kErr must match POLLERR");
static_assert(ToPollEventBits(PollEvent::kHup) == POLLHUP,
              "PollEvent::kHup must match POLLHUP");
#ifdef POLLRDHUP
static_assert(ToPollEventBits(PollEvent::kRdhup) == POLLRDHUP,
              "PollEvent::kRdhup must match POLLRDHUP");
#endif

// Verify multishot poll/accept flags match Linux UAPI.
static_assert(ToPollAddFlagBits(PollAddFlag::kNone) == 0,
              "PollAddFlag::kNone must be 0");
static_assert(ToPollAddFlagBits(PollAddFlag::kMulti) ==
                  static_cast<std::uint32_t>(IORING_POLL_ADD_MULTI),
              "PollAddFlag::kMulti must match IORING_POLL_ADD_MULTI");
static_assert(ToAcceptIoprioBits(AcceptIoprioFlag::kNone) == 0,
              "AcceptIoprioFlag::kNone must be 0");
static_assert(ToAcceptIoprioBits(AcceptIoprioFlag::kMultishot) ==
                  static_cast<std::uint16_t>(IORING_ACCEPT_MULTISHOT),
              "AcceptIoprioFlag::kMultishot must match IORING_ACCEPT_MULTISHOT");
static_assert(kAcceptMultishot ==
                  static_cast<std::uint16_t>(IORING_ACCEPT_MULTISHOT),
              "kAcceptMultishot must match IORING_ACCEPT_MULTISHOT");

// Verify Sqe::poll32_events matches struct io_uring_sqe layout.
static_assert(offsetof(Sqe, poll32_events) ==
                  offsetof(struct io_uring_sqe, poll32_events),
              "Sqe::poll32_events offset must match io_uring_sqe");
static_assert(sizeof(Sqe::poll32_events) ==
                  sizeof(decltype(std::declval<struct io_uring_sqe>()
                                      .poll32_events)),
              "Sqe::poll32_events size must match io_uring_sqe");

// PrepAccept passes `std::uint32_t*` for socklen_t*.
static_assert(sizeof(std::uint32_t) == sizeof(socklen_t),
              "std::uint32_t must match socklen_t size");
static_assert(alignof(std::uint32_t) == alignof(socklen_t),
              "std::uint32_t must match socklen_t alignment");
static_assert(std::is_unsigned_v<socklen_t>,
              "socklen_t must be unsigned");

bool IsTransientNetError(std::int32_t cqe_res) noexcept {
  return cqe_res == -EAGAIN ||
#if defined(EWOULDBLOCK) && EWOULDBLOCK != EAGAIN
         cqe_res == -EWOULDBLOCK ||
#endif
         cqe_res == -EINTR;
}

bool IsDisconnectNetError(std::int32_t cqe_res) noexcept {
  return cqe_res == -ECONNRESET || cqe_res == -EPIPE ||
         cqe_res == -ECONNABORTED || cqe_res == -ENOTCONN ||
         cqe_res == -ESHUTDOWN || cqe_res == -EPROTO;
}

}  // namespace te::io_uring
