#ifndef TE_IO_URING_IO_RING_TEST_ACCESS_H_
#define TE_IO_URING_IO_RING_TEST_ACCESS_H_

#include <cstddef>
#include <cstdint>

#include "te/io_uring/cqe.h"
#include "te/io_uring/io_ring.h"

namespace te::io_uring::detail {

struct IoUringTestAccess {
  // Overrides whether SubmitAndWait uses IORING_FEAT_EXT_ARG or the
  // IORING_OP_TIMEOUT + sentinel cancellation fallback path.
  static void SetUseExtArg(IoUring& ring, bool use_ext_arg) noexcept;
  static std::size_t StashedCqeCount(const IoUring& ring) noexcept;
  static void PushStashedCqe(IoUring& ring, const CqeView& cqe);
  // Executes the same seq_cst fence + relaxed sq.flags load decision used by
  // the SQPOLL submit path.
  static bool SqPollNeedsWakeup(const IoUring& ring) noexcept;
  static std::uint64_t EnterCallCount(const IoUring& ring) noexcept;
  static void ResetEnterCallCount(IoUring& ring) noexcept;
};

}  // namespace te::io_uring::detail

#endif  // TE_IO_URING_IO_RING_TEST_ACCESS_H_