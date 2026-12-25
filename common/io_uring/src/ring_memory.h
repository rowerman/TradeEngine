#ifndef TE_IO_URING_RING_MEMORY_H_
#define TE_IO_URING_RING_MEMORY_H_

#include <linux/io_uring.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <unistd.h>

#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <memory>

#include "sys_uring.h"
#include "te/io_uring/status.h"

namespace te::io_uring::detail {

static_assert(std::atomic<std::uint32_t>::is_always_lock_free,
              "io_uring ring indices require lock-free uint32_t atomics");

// Explicit C++17-legal atomic helpers for mmap'd ring uint32_t fields.
// Never cast mmap'd uint32_t* to std::atomic<uint32_t>* or pass raw uint32_t*
// to std::atomic_load_explicit.
inline std::uint32_t AtomicLoadRelaxed(const std::uint32_t* ptr) noexcept {
  assert(ptr != nullptr);
  return __atomic_load_n(ptr, __ATOMIC_RELAXED);
}

inline std::uint32_t AtomicLoadAcquire(const std::uint32_t* ptr) noexcept {
  assert(ptr != nullptr);
  return __atomic_load_n(ptr, __ATOMIC_ACQUIRE);
}

inline void AtomicStoreRelaxed(std::uint32_t* ptr,
                               std::uint32_t value) noexcept {
  assert(ptr != nullptr);
  __atomic_store_n(ptr, value, __ATOMIC_RELAXED);
}

inline void AtomicStoreRelease(std::uint32_t* ptr,
                               std::uint32_t value) noexcept {
  assert(ptr != nullptr);
  __atomic_store_n(ptr, value, __ATOMIC_RELEASE);
}

// Lifetime guard shared via weak_ptr with registered kernel resources
// (FixedBuffers, FixedFiles, ProvidedBufferRing) so they can safely skip
// UNREGISTER if the ring is already closing or destroyed.
class RingToken {
 public:
  RingToken() noexcept = default;
  ~RingToken() noexcept = default;

  RingToken(const RingToken&) = delete;
  RingToken& operator=(const RingToken&) = delete;
  RingToken(RingToken&&) = delete;
  RingToken& operator=(RingToken&&) = delete;

  bool is_alive() const noexcept {
    return alive_.load(std::memory_order_acquire);
  }

  void MarkClosing() noexcept {
    alive_.store(false, std::memory_order_release);
  }

 private:
  std::atomic<bool> alive_{true};
};

using MmapFn = void* (*)(void* addr, std::size_t length, int prot, int flags,
                         int fd, off_t offset);
using MunmapFn = int (*)(void* addr, std::size_t length);

struct RingMemoryHooks {
  MmapFn mmap_fn = &::mmap;
  MunmapFn munmap_fn = &::munmap;
  CloseFn close_fn = &::close;
};

class RingMemory {
 public:
  RingMemory() noexcept = default;
  ~RingMemory() noexcept;

  RingMemory(const RingMemory&) = delete;
  RingMemory& operator=(const RingMemory&) = delete;

  RingMemory(RingMemory&& other) noexcept;
  RingMemory& operator=(RingMemory&& other) noexcept;

  // Maps the SQ ring, CQ ring (reusing SQ mapping when IORING_FEAT_SINGLE_MMAP
  // is set), and SQEs array. When owns_fd is true, RingMemory takes ownership
  // of ring_fd and closes it on Reset()/destruction or on mapping failure.
  static StatusOr<RingMemory> Map(int ring_fd,
                                  const struct io_uring_params& params,
                                  bool owns_fd = true);

  static StatusOr<RingMemory> MapWithHooks(
      int ring_fd, const struct io_uring_params& params, bool owns_fd,
      const RingMemoryHooks& hooks);

  void Reset() noexcept;

  bool is_valid() const noexcept { return sq_ptr_ != nullptr; }
  explicit operator bool() const noexcept { return is_valid(); }

  int ring_fd() const noexcept { return ring_fd_; }
  std::uint32_t sq_entries() const noexcept { return sq_entries_; }
  std::uint32_t cq_entries() const noexcept { return cq_entries_; }
  std::uint32_t sq_ring_mask() const noexcept { return sq_ring_mask_; }
  std::uint32_t cq_ring_mask() const noexcept { return cq_ring_mask_; }
  std::uint32_t features() const noexcept { return features_; }

  bool is_single_mmap() const noexcept { return single_mmap_; }
  bool shares_cq_mapping() const noexcept {
    return sq_ptr_ != nullptr && cq_ptr_ == sq_ptr_;
  }
  bool has_nodrop() const noexcept {
    return (features_ & IORING_FEAT_NODROP) != 0;
  }
  bool has_ext_arg() const noexcept {
#ifdef IORING_FEAT_EXT_ARG
    return (features_ & IORING_FEAT_EXT_ARG) != 0;
#else
    return false;
#endif
  }

  std::size_t sq_ring_size() const noexcept { return sq_ring_sz_; }
  std::size_t cq_ring_size() const noexcept { return cq_ring_sz_; }
  std::size_t sqes_size() const noexcept { return sqes_sz_; }

  struct io_uring_sqe* sqes() noexcept { return sqes_ptr_; }
  const struct io_uring_sqe* sqes() const noexcept { return sqes_ptr_; }

  struct io_uring_cqe* cqes() noexcept { return cqes_; }
  const struct io_uring_cqe* cqes() const noexcept { return cqes_; }

  std::uint32_t* sq_array() noexcept { return sq_array_; }
  const std::uint32_t* sq_array() const noexcept { return sq_array_; }

  std::shared_ptr<RingToken> token() const noexcept { return token_; }
  std::weak_ptr<RingToken> weak_token() const noexcept { return token_; }

  std::uint32_t LoadSqHead() const noexcept {
    return AtomicLoadAcquire(sq_head_);
  }
  std::uint32_t LoadSqTail() const noexcept {
    return AtomicLoadRelaxed(sq_tail_);
  }
  void StoreSqTail(std::uint32_t value) noexcept {
    AtomicStoreRelease(sq_tail_, value);
  }
  std::uint32_t LoadSqFlags() const noexcept {
    return AtomicLoadRelaxed(sq_flags_);
  }
  std::uint32_t LoadSqDropped() const noexcept {
    return AtomicLoadRelaxed(sq_dropped_);
  }
  void StoreSqArrayEntry(std::uint32_t slot, std::uint32_t sqe_idx) noexcept {
    assert(sq_array_ != nullptr);
    assert(slot <= sq_ring_mask_);
    AtomicStoreRelaxed(&sq_array_[slot], sqe_idx);
  }

  std::uint32_t LoadCqHead() const noexcept {
    return AtomicLoadRelaxed(cq_head_);
  }
  void StoreCqHead(std::uint32_t value) noexcept {
    AtomicStoreRelease(cq_head_, value);
  }
  std::uint32_t LoadCqTail() const noexcept {
    return AtomicLoadAcquire(cq_tail_);
  }
  std::uint32_t LoadCqOverflow() const noexcept {
    return AtomicLoadRelaxed(cq_overflow_);
  }

 private:
  void MoveFrom(RingMemory&& other) noexcept;

  int ring_fd_ = -1;
  bool owns_fd_ = false;
  bool single_mmap_ = false;
  std::uint32_t features_ = 0;

  std::uint32_t sq_entries_ = 0;
  std::uint32_t cq_entries_ = 0;
  std::uint32_t sq_ring_mask_ = 0;
  std::uint32_t cq_ring_mask_ = 0;

  void* sq_ptr_ = nullptr;
  std::size_t sq_ring_sz_ = 0;

  void* cq_ptr_ = nullptr;
  std::size_t cq_ring_sz_ = 0;

  struct io_uring_sqe* sqes_ptr_ = nullptr;
  std::size_t sqes_sz_ = 0;

  std::uint32_t* sq_head_ = nullptr;
  std::uint32_t* sq_tail_ = nullptr;
  std::uint32_t* sq_flags_ = nullptr;
  std::uint32_t* sq_dropped_ = nullptr;
  std::uint32_t* sq_array_ = nullptr;

  std::uint32_t* cq_head_ = nullptr;
  std::uint32_t* cq_tail_ = nullptr;
  std::uint32_t* cq_overflow_ = nullptr;
  struct io_uring_cqe* cqes_ = nullptr;

  std::shared_ptr<RingToken> token_;
  RingMemoryHooks hooks_{};
};

}  // namespace te::io_uring::detail

#endif  // TE_IO_URING_RING_MEMORY_H_
