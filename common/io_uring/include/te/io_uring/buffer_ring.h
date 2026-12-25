#ifndef TE_IO_URING_BUFFER_RING_H_
#define TE_IO_URING_BUFFER_RING_H_

#include <cstdint>
#include <memory>

#include "te/io_uring/io_ring.h"
#include "te/io_uring/opcodes.h"
#include "te/io_uring/sqe.h"
#include "te/io_uring/status.h"

namespace te::io_uring {

// Public, kernel-header-independent `sqe->ioprio` bit matching Linux
// IORING_RECV_MULTISHOT (verified via static_assert in src/buffer_ring.cc).
enum class RecvIoprioFlag : std::uint16_t {
  kNone = 0,
  kMultishot = 1U << 1,
};

constexpr std::uint16_t ToRecvIoprioBits(RecvIoprioFlag flag) noexcept {
  return static_cast<std::uint16_t>(flag);
}

inline constexpr std::uint16_t kRecvMultishot =
    ToRecvIoprioBits(RecvIoprioFlag::kMultishot);

// Pre-registered provided buffer ring backed by IORING_REGISTER_PBUF_RING.
//
// Buffers are handed out by the kernel when an SQE carries
// `SqeFlag::kBufferSelect` and `sqe->buf_group == buf_group()`. The selected
// buffer ID is reported in the CQE via `CqeView::BufferId()` (when
// `CqeView::HasBuffer()` is true). Callers MUST call Recycle(bid) only after
// the corresponding CQE has been reaped so the kernel no longer accesses it.
//
// Lifetime contracts:
// - Holds a weak reference to IoUring's internal RingToken. If the owning
//   IoUring is destroyed first, Unregister() and the destructor safely skip
//   IORING_UNREGISTER_PBUF_RING so a closed/reused fd is never touched.
// - Recycle() publishes the ring tail with __ATOMIC_RELEASE.
// - Unregister() is idempotent and unmaps the ring / frees buffer storage
//   after unregistering from a live ring.
// - Single-threaded ownership matching IoUring.
class ProvidedBufferRing {
 public:
  // Validates `ring_entries` (power of two in (0, 32768]) and `buffer_size`
  // (> 0), allocates a page-aligned buffer ring and page-aligned buffer
  // storage, populates all entries, and registers the ring with `buf_group`.
  static StatusOr<std::unique_ptr<ProvidedBufferRing>> Create(
      IoUring& ring, std::uint16_t buf_group, std::uint32_t ring_entries,
      std::uint32_t buffer_size);

  ~ProvidedBufferRing() noexcept;

  ProvidedBufferRing(const ProvidedBufferRing&) = delete;
  ProvidedBufferRing& operator=(const ProvidedBufferRing&) = delete;
  ProvidedBufferRing(ProvidedBufferRing&& other) noexcept;
  ProvidedBufferRing& operator=(ProvidedBufferRing&& other) noexcept;

  std::uint16_t buf_group() const noexcept;
  std::uint32_t ring_entries() const noexcept;
  std::uint32_t buffer_size() const noexcept;

  // Number of distinct buffer IDs currently checked out via GetBuffer() and
  // not yet passed to Recycle() / RecycleBatch(). Diagnostic only.
  std::uint32_t in_use_count() const noexcept;

  bool is_registered() const noexcept;

  // Returns the backing storage for `bid`, or nullptr if `bid` is out of range
  // or the ring is not registered. The non-const overload marks `bid` as
  // checked out for in_use_count() accounting (idempotent until recycled); the
  // const overload is a pure read-only lookup that does not affect
  // checked_out/in_use_count().
  void* GetBuffer(std::uint16_t bid) noexcept;
  const void* GetBuffer(std::uint16_t bid) const noexcept;

  // Returns `bid` to the kernel-provided buffer ring by writing its
  // addr/len/bid into the next slot and publishing the advancing tail with
  // __ATOMIC_RELEASE. Out-of-range bids and calls after Unregister() are
  // ignored.
  void Recycle(std::uint16_t bid) noexcept;

  // Batch variant of Recycle(): writes all valid bids and publishes the tail
  // once. Invalid bids are skipped. Safely no-op for `bids == nullptr` or
  // `count == 0`.
  void RecycleBatch(const std::uint16_t* bids, std::uint32_t count) noexcept;

  // Unregisters the buffer ring from the ring (if still alive), unmaps the
  // ring memory, and frees buffer storage. Idempotent once unregistered.
  Status Unregister();

 private:
  struct Impl;

  explicit ProvidedBufferRing(std::unique_ptr<Impl> impl) noexcept;

  std::unique_ptr<Impl> impl_;
};

// Prepares an IORING_OP_RECV SQE that selects a buffer from `buf_group` via
// IOSQE_BUFFER_SELECT. `sqe->addr` is set to 0 (`len` is the max receive
// length; kernel-side buffer selection uses the registered buffer size).
// Safely no-op when `sqe == nullptr`.
inline void PrepRecvProvided(Sqe* sqe, int fd, std::uint32_t len,
                             std::uint16_t buf_group,
                             std::uint32_t msg_flags = 0,
                             std::uint64_t user_data = 0) noexcept {
  if (sqe == nullptr) {
    return;
  }
  SqeBuilder(sqe)
      .SetOpcode(Opcode::kRecv)
      .SetFlags(SqeFlag::kBufferSelect)
      .SetFd(fd)
      .SetAddr(std::uint64_t{0})
      .SetLen(len)
      .SetBufGroup(buf_group)
      .SetUserData(user_data);
  sqe->msg_flags = msg_flags;
}

// Prepares a multishot IORING_OP_RECV SQE with IOSQE_BUFFER_SELECT and
// IORING_RECV_MULTISHOT in `sqe->ioprio`.
//
// Lifetime contract: one SQE produces repeated CQEs while
// `CqeView::HasMore() == true`. Keep `buf_group` registered and recycle
// consumed buffer IDs promptly. When the buffer group is exhausted, the
// kernel completes the request with `-ENOBUFS` and clears `HasMore()`, so
// callers must recycle buffers and re-arm. `len == 0` uses the selected
// buffer's registered size with no per-CQE byte cap; `MSG_WAITALL` is rejected
// by the kernel with `-EINVAL`. Safely no-op when `sqe == nullptr`.
inline void PrepRecvMultishotProvided(Sqe* sqe, int fd, std::uint32_t len,
                                      std::uint16_t buf_group,
                                      std::uint32_t msg_flags = 0,
                                      std::uint64_t user_data = 0) noexcept {
  if (sqe == nullptr) {
    return;
  }
  SqeBuilder(sqe)
      .SetOpcode(Opcode::kRecv)
      .SetFlags(SqeFlag::kBufferSelect)
      .SetIoprio(ToRecvIoprioBits(RecvIoprioFlag::kMultishot))
      .SetFd(fd)
      .SetAddr(std::uint64_t{0})
      .SetLen(len)
      .SetBufGroup(buf_group)
      .SetUserData(user_data);
  sqe->msg_flags = msg_flags;
}

}  // namespace te::io_uring

#endif  // TE_IO_URING_BUFFER_RING_H_
