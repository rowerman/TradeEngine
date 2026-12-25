#include "te/io_uring/sqe.h"

#include <linux/io_uring.h>

#include <cstddef>

#include "sys_uring.h"

namespace te::io_uring {

// Verify exact ABI compatibility between te::io_uring::Sqe and Linux
// struct io_uring_sqe.
static_assert(sizeof(Sqe) == sizeof(struct io_uring_sqe),
              "Sqe size must match struct io_uring_sqe");
static_assert(alignof(Sqe) == alignof(struct io_uring_sqe),
              "Sqe alignment must match struct io_uring_sqe");

static_assert(offsetof(Sqe, opcode) == offsetof(struct io_uring_sqe, opcode));
static_assert(offsetof(Sqe, flags) == offsetof(struct io_uring_sqe, flags));
static_assert(offsetof(Sqe, ioprio) == offsetof(struct io_uring_sqe, ioprio));
static_assert(offsetof(Sqe, fd) == offsetof(struct io_uring_sqe, fd));
static_assert(offsetof(Sqe, off) == offsetof(struct io_uring_sqe, off));
static_assert(offsetof(Sqe, addr2) == offsetof(struct io_uring_sqe, addr2));
static_assert(offsetof(Sqe, addr) == offsetof(struct io_uring_sqe, addr));
static_assert(offsetof(Sqe, splice_off_in) ==
              offsetof(struct io_uring_sqe, splice_off_in));
static_assert(offsetof(Sqe, len) == offsetof(struct io_uring_sqe, len));
static_assert(offsetof(Sqe, rw_flags) ==
              offsetof(struct io_uring_sqe, rw_flags));
static_assert(offsetof(Sqe, fsync_flags) ==
              offsetof(struct io_uring_sqe, fsync_flags));
static_assert(offsetof(Sqe, poll32_events) ==
              offsetof(struct io_uring_sqe, poll32_events));
static_assert(offsetof(Sqe, msg_flags) ==
              offsetof(struct io_uring_sqe, msg_flags));
static_assert(offsetof(Sqe, timeout_flags) ==
              offsetof(struct io_uring_sqe, timeout_flags));
static_assert(offsetof(Sqe, accept_flags) ==
              offsetof(struct io_uring_sqe, accept_flags));
static_assert(offsetof(Sqe, cancel_flags) ==
              offsetof(struct io_uring_sqe, cancel_flags));
static_assert(offsetof(Sqe, open_flags) ==
              offsetof(struct io_uring_sqe, open_flags));
static_assert(offsetof(Sqe, statx_flags) ==
              offsetof(struct io_uring_sqe, statx_flags));
static_assert(offsetof(Sqe, fadvise_advice) ==
              offsetof(struct io_uring_sqe, fadvise_advice));
static_assert(offsetof(Sqe, splice_flags) ==
              offsetof(struct io_uring_sqe, splice_flags));
static_assert(offsetof(Sqe, msg_ring_flags) ==
              offsetof(struct io_uring_sqe, msg_ring_flags));
static_assert(offsetof(Sqe, user_data) ==
              offsetof(struct io_uring_sqe, user_data));
static_assert(offsetof(Sqe, buf_index) ==
              offsetof(struct io_uring_sqe, buf_index));
static_assert(offsetof(Sqe, buf_group) ==
              offsetof(struct io_uring_sqe, buf_group));
static_assert(offsetof(Sqe, personality) ==
              offsetof(struct io_uring_sqe, personality));
static_assert(offsetof(Sqe, splice_fd_in) ==
              offsetof(struct io_uring_sqe, splice_fd_in));
static_assert(offsetof(Sqe, file_index) ==
              offsetof(struct io_uring_sqe, file_index));
static_assert(offsetof(Sqe, optlen) == offsetof(struct io_uring_sqe, optlen));
static_assert(offsetof(Sqe, addr3) == offsetof(struct io_uring_sqe, addr3));
static_assert(offsetof(Sqe, optval) == offsetof(struct io_uring_sqe, optval));

// Verify every public SqeFlag value matches <linux/io_uring.h>.
static_assert(ToSqeFlagBits(SqeFlag::kFixedFile) == IOSQE_FIXED_FILE);
static_assert(ToSqeFlagBits(SqeFlag::kIoDrain) == IOSQE_IO_DRAIN);
static_assert(ToSqeFlagBits(SqeFlag::kIoLink) == IOSQE_IO_LINK);
static_assert(ToSqeFlagBits(SqeFlag::kIoHardlink) == IOSQE_IO_HARDLINK);
static_assert(ToSqeFlagBits(SqeFlag::kAsync) == IOSQE_ASYNC);
static_assert(ToSqeFlagBits(SqeFlag::kBufferSelect) == IOSQE_BUFFER_SELECT);
static_assert(ToSqeFlagBits(SqeFlag::kCqeSkipSuccess) ==
              IOSQE_CQE_SKIP_SUCCESS);

SqeBuilder& SqeBuilder::SetOpcode(Opcode op) noexcept {
  sqe_->opcode = detail::ToKernelOpcode(op);
  return *this;
}

}  // namespace te::io_uring
