#ifndef TE_IO_URING_IO_RING_TEST_ACCESS_H_
#define TE_IO_URING_IO_RING_TEST_ACCESS_H_

#include <cstddef>

#include "te/io_uring/cqe.h"
#include "te/io_uring/io_ring.h"

namespace te::io_uring::detail {

struct IoUringTestAccess {
  // Overrides whether SubmitAndWait uses IORING_FEAT_EXT_ARG or the
  // IORING_OP_TIMEOUT + sentinel cancellation fallback path.
  static void SetUseExtArg(IoUring& ring, bool use_ext_arg) noexcept;
  static std::size_t StashedCqeCount(const IoUring& ring) noexcept;
  static void PushStashedCqe(IoUring& ring, const CqeView& cqe);
};

}  // namespace te::io_uring::detail

#endif  // TE_IO_URING_IO_RING_TEST_ACCESS_H_