#ifndef TE_IO_URING_CQE_OPS_H_
#define TE_IO_URING_CQE_OPS_H_

#include <cstddef>
#include <cstdint>

#include "ring_memory.h"
#include "te/io_uring/cqe.h"
#include "te/io_uring/status.h"

namespace te::io_uring::detail {

using EnterFn = int (*)(int fd, std::uint32_t to_submit,
                        std::uint32_t min_complete, std::uint32_t flags,
                        const void* arg, std::size_t arg_sz);

// Returns the number of completed CQEs currently visible between cq.head and
// cq.tail (using acquire load on cq.tail and unsigned 32-bit wrap-around).
std::size_t CqAvailable(const RingMemory& ring) noexcept;

// Copies up to `min(available, max_count)` CQEs into `out` without advancing
// cq.head. Returns 0 if `out == nullptr`, `max_count == 0`, or `!ring`.
std::size_t PeekBatchCqe(const RingMemory& ring, CqeView* out,
                         std::size_t max_count) noexcept;

// Advances cq.head by `count` with release memory ordering so the kernel may
// reuse consumed CQ slots. No-op when `count == 0`.
void CqAdvance(RingMemory& ring, std::size_t count) noexcept;

// Flushes kernel CQ overflow entries into the CQ ring via
// io_uring_enter(fd, 0, 0, IORING_ENTER_GETEVENTS, nullptr, 0) when
// IORING_SQ_CQ_OVERFLOW is set and the CQ ring has free capacity.
// Zero syscalls when IORING_SQ_CQ_OVERFLOW is clear or the CQ ring is full.
Status FlushCqOverflow(RingMemory& ring);

// Injectable variant for deterministic unit testing of -EINTR retries,
// kernel error codes, and full-CQ / no-progress termination.
Status FlushCqOverflowWithFn(RingMemory& ring, EnterFn enter_fn);

}  // namespace te::io_uring::detail

#endif  // TE_IO_URING_CQE_OPS_H_
