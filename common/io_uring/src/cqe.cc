#include "cqe_ops.h"

#include <linux/io_uring.h>

#include <algorithm>
#include <cassert>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "sys_uring.h"

namespace te::io_uring {

// Verify ABI assumptions between CqeView and Linux `struct io_uring_cqe`.
static_assert(sizeof(CqeView) == sizeof(struct io_uring_cqe),
              "CqeView size must match struct io_uring_cqe");
static_assert(alignof(CqeView) == alignof(struct io_uring_cqe),
              "CqeView alignment must match struct io_uring_cqe");
static_assert(offsetof(struct io_uring_cqe, user_data) == 0);
static_assert(offsetof(struct io_uring_cqe, res) == sizeof(std::uint64_t));
static_assert(offsetof(struct io_uring_cqe, flags) ==
              sizeof(std::uint64_t) + sizeof(std::int32_t));

// Verify every public CqeFlag value matches <linux/io_uring.h>.
static_assert(ToCqeFlagBits(CqeFlag::kBuffer) == IORING_CQE_F_BUFFER);
static_assert(ToCqeFlagBits(CqeFlag::kMore) == IORING_CQE_F_MORE);
static_assert(ToCqeFlagBits(CqeFlag::kSockNonempty) ==
              IORING_CQE_F_SOCK_NONEMPTY);
static_assert(ToCqeFlagBits(CqeFlag::kNotif) == IORING_CQE_F_NOTIF);

namespace detail {

std::size_t CqAvailable(const RingMemory& ring) noexcept {
  if (!ring.is_valid()) {
    return 0;
  }
  const std::uint32_t head = ring.LoadCqHead();
  const std::uint32_t tail = ring.LoadCqTail();
  return static_cast<std::uint32_t>(tail - head);
}

std::size_t PeekBatchCqe(const RingMemory& ring, CqeView* out,
                         std::size_t max_count) noexcept {
  if (!ring.is_valid() || out == nullptr || max_count == 0) {
    return 0;
  }

  const std::uint32_t head = ring.LoadCqHead();
  const std::uint32_t tail = ring.LoadCqTail();  // __ATOMIC_ACQUIRE
  const std::uint32_t available = static_cast<std::uint32_t>(tail - head);
  if (available == 0) {
    return 0;
  }

  const std::size_t count = std::min<std::size_t>(available, max_count);
  const std::uint32_t mask = ring.cq_ring_mask();
  const struct io_uring_cqe* cqes = ring.cqes();

  for (std::size_t i = 0; i < count; ++i) {
    const std::uint32_t slot =
        static_cast<std::uint32_t>(head + static_cast<std::uint32_t>(i)) & mask;
    struct io_uring_cqe raw{};
    std::memcpy(&raw, &cqes[slot], sizeof(raw));
    out[i] = CqeView(raw.user_data, raw.res, raw.flags);
  }
  return count;
}

void CqAdvance(RingMemory& ring, std::size_t count) noexcept {
  if (count == 0) {
    return;
  }
  assert(ring.is_valid());
  const std::uint32_t head = ring.LoadCqHead();
#ifndef NDEBUG
  const std::uint32_t tail = ring.LoadCqTail();
  const std::uint32_t available = static_cast<std::uint32_t>(tail - head);
  assert(count <= available);
#endif
  ring.StoreCqHead(static_cast<std::uint32_t>(
      head + static_cast<std::uint32_t>(count)));  // __ATOMIC_RELEASE
}

Status FlushCqOverflowWithFn(RingMemory& ring, EnterFn enter_fn) {
  if (!ring.is_valid()) {
    return Status::Error(StatusCode::kInvalidArgument,
                         "FlushCqOverflow: invalid ring");
  }
  if (enter_fn == nullptr) {
    return Status::Error(StatusCode::kInvalidArgument,
                         "FlushCqOverflow: null enter_fn");
  }

  if ((ring.LoadSqFlags() & IORING_SQ_CQ_OVERFLOW) == 0) {
    return Status::Ok();
  }

  const std::size_t cq_cap = ring.cq_entries();
  while ((ring.LoadSqFlags() & IORING_SQ_CQ_OVERFLOW) != 0) {
    const std::size_t before = CqAvailable(ring);
    if (before >= cq_cap) {
      // CQ ring is completely full; caller must drain before retrying flush.
      return Status::Ok();
    }

    const int ret = enter_fn(ring.ring_fd(), 0, 0, IORING_ENTER_GETEVENTS,
                             nullptr, 0);
    if (ret < 0) {
      if (ret == -EINTR) {
        continue;
      }
      return ErrnoToStatus(ret, "io_uring_enter(GETEVENTS)");
    }

    // Avoid spinning if a successful call neither cleared overflow nor made
    // new CQEs visible in the CQ ring.
    if ((ring.LoadSqFlags() & IORING_SQ_CQ_OVERFLOW) != 0 &&
        CqAvailable(ring) == before) {
      return Status::Ok();
    }
  }

  return Status::Ok();
}

Status FlushCqOverflow(RingMemory& ring) {
  return FlushCqOverflowWithFn(ring, &IoUringEnter);
}

}  // namespace detail

}  // namespace te::io_uring
