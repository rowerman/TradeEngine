#ifndef TE_IO_URING_FIXED_BUFFERS_H_
#define TE_IO_URING_FIXED_BUFFERS_H_

#include <cstddef>
#include <cstdint>
#include <memory>

#include "te/io_uring/io_ring.h"
#include "te/io_uring/opcodes.h"
#include "te/io_uring/sqe.h"
#include "te/io_uring/status.h"

namespace te::io_uring {

// Lightweight handle representing a borrowed slot from FixedBuffers.
// The caller MUST return the slot via FixedBuffers::Release(lease.index())
// only after all SQEs referencing it have completed (CQEs reaped).
class FixedBufferLease {
 public:
  FixedBufferLease() noexcept = default;
  FixedBufferLease(std::uint16_t index, void* data, std::size_t size) noexcept
      : data_(data), size_(size), index_(index) {}

  std::uint16_t index() const noexcept { return index_; }
  void* data() noexcept { return data_; }
  const void* data() const noexcept { return data_; }
  std::size_t size() const noexcept { return size_; }

 private:
  void* data_ = nullptr;
  std::size_t size_ = 0;
  std::uint16_t index_ = 0;
};

// Pre-registered page-aligned buffer pool backed by IORING_REGISTER_BUFFERS.
//
// Lifetime contracts:
// - Holds a weak reference to IoUring's internal RingToken. If the owning
//   IoUring is destroyed first, Unregister() and ~FixedBuffers() safely skip
//   IORING_UNREGISTER_BUFFERS so a closed/reused fd is never touched.
// - Explicit Unregister() refuses to unregister or free backing memory while
//   inflight_count() > 0 (returns StatusCode::kBusy).
// - Callers must Release() every acquired slot before destroying FixedBuffers
//   (enforced by assert in Debug builds).
// - Single-threaded ownership matching IoUring.
class FixedBuffers {
 public:
  // Allocates `buffer_count` page-aligned zeroed buffers of `buffer_size` bytes
  // each and registers them with `ring`.
  static StatusOr<std::unique_ptr<FixedBuffers>> Create(
      IoUring& ring, std::size_t buffer_count, std::size_t buffer_size);

  ~FixedBuffers() noexcept;

  FixedBuffers(const FixedBuffers&) = delete;
  FixedBuffers& operator=(const FixedBuffers&) = delete;
  FixedBuffers(FixedBuffers&&) = delete;
  FixedBuffers& operator=(FixedBuffers&&) = delete;

  // Borrows an available buffer slot and increments inflight_count().
  // Returns StatusCode::kResourceExhausted when all slots are currently in use.
  StatusOr<FixedBufferLease> Acquire();

  // Returns a previously acquired slot and decrements inflight_count().
  // Rejects out-of-range indices and double releases with
  // StatusCode::kInvalidArgument.
  Status Release(std::uint16_t index);

  // Unregisters the buffers from the ring (if still alive) and frees backing
  // memory. Idempotent once unregistered. Returns StatusCode::kBusy without
  // unregistering or freeing if inflight_count() > 0.
  Status Unregister();

  std::size_t buffer_count() const noexcept;
  std::size_t buffer_size() const noexcept;
  std::size_t inflight_count() const noexcept;
  bool is_registered() const noexcept;

 private:
  struct Impl;

  explicit FixedBuffers(std::unique_ptr<Impl> impl) noexcept;

  std::unique_ptr<Impl> impl_;
};

// SQE preparation helpers for registered fixed buffers.
// Safely no-op when `sqe == nullptr`.
inline void PrepReadFixed(Sqe* sqe, int fd, void* buf, std::uint32_t nbytes,
                          std::uint64_t offset, std::uint16_t buf_index,
                          std::uint64_t user_data = 0) noexcept {
  if (sqe == nullptr) {
    return;
  }
  SqeBuilder(sqe)
      .SetOpcode(Opcode::kReadFixed)
      .SetFd(fd)
      .SetAddr(buf)
      .SetLen(nbytes)
      .SetOffset(offset)
      .SetBufIndex(buf_index)
      .SetUserData(user_data);
}

inline void PrepWriteFixed(Sqe* sqe, int fd, const void* buf,
                           std::uint32_t nbytes, std::uint64_t offset,
                           std::uint16_t buf_index,
                           std::uint64_t user_data = 0) noexcept {
  if (sqe == nullptr) {
    return;
  }
  SqeBuilder(sqe)
      .SetOpcode(Opcode::kWriteFixed)
      .SetFd(fd)
      .SetAddr(buf)
      .SetLen(nbytes)
      .SetOffset(offset)
      .SetBufIndex(buf_index)
      .SetUserData(user_data);
}

}  // namespace te::io_uring

#endif  // TE_IO_URING_FIXED_BUFFERS_H_
