#ifndef TE_IO_URING_OPS_FILE_H_
#define TE_IO_URING_OPS_FILE_H_

#include <cstdint>

#include "te/io_uring/opcodes.h"
#include "te/io_uring/sqe.h"

struct iovec;

namespace te::io_uring {

// Sentinel offset telling Linux io_uring to read/write at the file
// descriptor's current position rather than an explicit byte offset.
inline constexpr std::uint64_t kCurrentFileOffset =
    static_cast<std::uint64_t>(-1);

// Public, kernel-header-independent fsync flag bits matching Linux
// IORING_FSYNC_*. Exact values are verified via static_assert in
// src/ops_file.cc.
enum class FsyncFlag : std::uint32_t {
  kNone = 0,
  kDatasync = 1U << 0,
};

constexpr std::uint32_t ToFsyncFlagBits(FsyncFlag flag) noexcept {
  return static_cast<std::uint32_t>(flag);
}

// File async I/O SQE preparation helpers.
//
// Common contracts:
// - `sqe == nullptr` is safely ignored (no-op).
// - `offset == kCurrentFileOffset` (`static_cast<std::uint64_t>(-1)`) uses the
//   file descriptor's current file offset (matching Linux io_uring semantics).
// - Lifetime: `buf` (or `iovecs` and all buffers referenced by its elements)
//   MUST remain valid and unmodified until the corresponding CQE is reaped.
// - Layering flags: optional SQE flags (e.g. `SqeFlag::kIoLink`,
//   `SqeFlag::kFixedFile`) or `sqe->rw_flags` can be applied to `*sqe` after
//   calling any `Prep*` helper.
// - Short read/write & IOSQE_IO_LINK contract:
//   Callers MUST always inspect `cqe.res()` and explicitly loop/submit any
//   remaining bytes on partial transfers (`0 <= cqe.res() < expected`).
//   NOTE (empirical kernel behavior on Linux 6.8.0-155-generic): on modern
//   Linux io_uring, `SqeFlag::kIoLink` (`IOSQE_IO_LINK`) cancels subsequent
//   linked SQEs with `-ECANCELED` on BOTH negative errors (`cqe.res() < 0`)
//   AND short reads/writes (`0 <= cqe.res() < expected`, e.g., when a pipe or
//   file returns fewer bytes than requested). On older/other kernel paths where
//   short transfers do not fail a link, or if `SqeFlag::kIoHardlink` is used,
//   a following `PrepFdatasync` / `PrepFsync` would still run after a partial
//   write — so callers must never rely solely on link cancellation OR assume
//   continuation without checking `cqe.res()` explicitly.

inline void PrepRead(Sqe* sqe, int fd, void* buf, std::uint32_t nbytes,
                     std::uint64_t offset,
                     std::uint64_t user_data = 0) noexcept {
  if (sqe == nullptr) {
    return;
  }
  SqeBuilder(sqe)
      .SetOpcode(Opcode::kRead)
      .SetFd(fd)
      .SetAddr(buf)
      .SetLen(nbytes)
      .SetOffset(offset)
      .SetUserData(user_data);
}

inline void PrepWrite(Sqe* sqe, int fd, const void* buf, std::uint32_t nbytes,
                      std::uint64_t offset,
                      std::uint64_t user_data = 0) noexcept {
  if (sqe == nullptr) {
    return;
  }
  SqeBuilder(sqe)
      .SetOpcode(Opcode::kWrite)
      .SetFd(fd)
      .SetAddr(buf)
      .SetLen(nbytes)
      .SetOffset(offset)
      .SetUserData(user_data);
}

inline void PrepReadv(Sqe* sqe, int fd, const struct iovec* iovecs,
                      std::uint32_t nr_vecs, std::uint64_t offset,
                      std::uint64_t user_data = 0) noexcept {
  if (sqe == nullptr) {
    return;
  }
  SqeBuilder(sqe)
      .SetOpcode(Opcode::kReadv)
      .SetFd(fd)
      .SetAddr(iovecs)
      .SetLen(nr_vecs)
      .SetOffset(offset)
      .SetUserData(user_data);
}

inline void PrepWritev(Sqe* sqe, int fd, const struct iovec* iovecs,
                       std::uint32_t nr_vecs, std::uint64_t offset,
                       std::uint64_t user_data = 0) noexcept {
  if (sqe == nullptr) {
    return;
  }
  SqeBuilder(sqe)
      .SetOpcode(Opcode::kWritev)
      .SetFd(fd)
      .SetAddr(iovecs)
      .SetLen(nr_vecs)
      .SetOffset(offset)
      .SetUserData(user_data);
}

inline void PrepFsync(Sqe* sqe, int fd,
                      std::uint32_t fsync_flags =
                          ToFsyncFlagBits(FsyncFlag::kNone),
                      std::uint64_t user_data = 0) noexcept {
  if (sqe == nullptr) {
    return;
  }
  SqeBuilder(sqe).SetOpcode(Opcode::kFsync).SetFd(fd).SetUserData(user_data);
  sqe->fsync_flags = fsync_flags;
}

inline void PrepFdatasync(Sqe* sqe, int fd,
                          std::uint64_t user_data = 0) noexcept {
  PrepFsync(sqe, fd, ToFsyncFlagBits(FsyncFlag::kDatasync), user_data);
}

}  // namespace te::io_uring

#endif  // TE_IO_URING_OPS_FILE_H_
