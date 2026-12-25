#ifndef TE_IO_URING_FIXED_FILES_H_
#define TE_IO_URING_FIXED_FILES_H_

#include <cassert>
#include <cstdint>
#include <limits>
#include <memory>

#include "te/io_uring/io_ring.h"
#include "te/io_uring/opcodes.h"
#include "te/io_uring/sqe.h"
#include "te/io_uring/status.h"

namespace te::io_uring {

// Pre-registered sparse fixed file descriptor table backed by
// IORING_REGISTER_FILES (initialized with -1 empty sparse slots) and dynamic
// slot updates via IORING_REGISTER_FILES_UPDATE.
//
// NOTE (empirical Linux 6.8 ABI): IORING_REGISTER_FILES represents empty
// sparse slots with `-1`. `IORING_REGISTER_FILES_SKIP` (`-2`) is only valid
// in IORING_REGISTER_FILES_UPDATE (meaning "leave this slot unchanged" during
// a batch update); passing `-2` to IORING_REGISTER_FILES fails with `-EBADF`.
//
// Ownership and lifetime contracts:
// - Holds a weak reference to IoUring's internal RingToken. If the owning
//   IoUring is destroyed first, Unregister() and ~FixedFiles() safely skip
//   IORING_UNREGISTER_FILES so a closed/reused fd is never touched.
// - Register(fd) and Update(slot, fd) register a kernel reference to `fd`'s
//   open file description; they do NOT take ownership of the caller's numeric
//   `fd`. Callers may close `fd` afterward if operating solely via direct
//   descriptors, or close it separately.
// - After reaping a successful PrepCloseDirect() CQE, call
//   MarkSlotClosed(slot) so user-space slot tracking stays in sync without an
//   extra syscall.
// - Single-threaded ownership matching IoUring.
class FixedFiles {
 public:
  // Allocates and registers a sparse table of `capacity` empty slots
  // initialized with `-1` (empty slot sentinel for IORING_REGISTER_FILES).
  // Rejects `capacity == 0` and `capacity == UINT32_MAX` (prevents
  // `slot_index + 1` overflow in PrepCloseDirect) with
  // StatusCode::kInvalidArgument.
  static StatusOr<std::unique_ptr<FixedFiles>> Create(IoUring& ring,
                                                      std::uint32_t capacity);

  ~FixedFiles() noexcept;

  FixedFiles(const FixedFiles&) = delete;
  FixedFiles& operator=(const FixedFiles&) = delete;
  FixedFiles(FixedFiles&&) = delete;
  FixedFiles& operator=(FixedFiles&&) = delete;

  // Allocates a free slot, updates the kernel table via
  // IORING_REGISTER_FILES_UPDATE, and returns the assigned slot index.
  // Returns:
  // - StatusCode::kInvalidArgument if `fd < 0` or the table is unregistered.
  // - StatusCode::kResourceExhausted when all slots are currently occupied.
  // - StatusCode::kBadFileDescriptor if the owning IoUring has been destroyed.
  StatusOr<std::uint32_t> Register(int fd);

  // Updates an existing slot index in the kernel table via
  // IORING_REGISTER_FILES_UPDATE.
  // Pass `fd >= 0` to install/replace the file descriptor at `slot`, or
  // `fd == -1` to clear/unregister the slot back to free state.
  // Rejects `slot >= capacity()`, `fd < -1`, or unregistered tables with
  // StatusCode::kInvalidArgument.
  Status Update(std::uint32_t slot, int fd);

  // Clears an active slot in the kernel table with -1 via
  // IORING_REGISTER_FILES_UPDATE and marks it free for reuse.
  // Rejects out-of-range or inactive slots with StatusCode::kInvalidArgument.
  Status Remove(std::uint32_t slot);

  // Marks a previously active slot free in user-space tracking without issuing
  // a syscall. Invoke after reaping a successful PrepCloseDirect() CQE so the
  // slot can be reused by Register(). No-op if `slot` is out of range or
  // already free.
  void MarkSlotClosed(std::uint32_t slot) noexcept;

  // Unregisters the fixed file table from the ring (if still alive).
  // Idempotent once unregistered.
  Status Unregister();

  std::uint32_t capacity() const noexcept;
  std::uint32_t active_count() const noexcept;
  bool is_registered() const noexcept;

 private:
  struct Impl;

  explicit FixedFiles(std::unique_ptr<Impl> impl) noexcept;

  std::unique_ptr<Impl> impl_;
};

// Prepares an IORING_OP_CLOSE SQE targeting a direct (fixed-table) descriptor.
//
// IMPORTANT: Direct close encodes the slot via `sqe->file_index = slot_index +
// 1` with `sqe->fd = 0` and MUST NOT set `SqeFlag::kFixedFile`
// (`IOSQE_FIXED_FILE`).
// Safely no-op when `sqe == nullptr`.
inline void PrepCloseDirect(Sqe* sqe, std::uint32_t slot_index,
                            std::uint64_t user_data = 0) noexcept {
  if (sqe == nullptr) {
    return;
  }
  assert(slot_index < std::numeric_limits<std::uint32_t>::max() &&
         "PrepCloseDirect: slot_index + 1 would overflow uint32_t");
  SqeBuilder(sqe)
      .SetOpcode(Opcode::kClose)
      .SetFd(0)
      .SetFileIndex(slot_index + 1U)
      .SetUserData(user_data);
}

}  // namespace te::io_uring

#endif  // TE_IO_URING_FIXED_FILES_H_
