#include "ring_memory.h"

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <utility>

namespace te::io_uring::detail {
namespace {

inline bool CheckedMulAdd(std::size_t base, std::size_t count,
                          std::size_t elem_size, std::size_t* out) noexcept {
  if (elem_size != 0 &&
      count > std::numeric_limits<std::size_t>::max() / elem_size) {
    return false;
  }
  const std::size_t product = count * elem_size;
  if (base > std::numeric_limits<std::size_t>::max() - product) {
    return false;
  }
  *out = base + product;
  return true;
}

inline bool OffsetFits(std::size_t size, std::size_t offset,
                       std::size_t field_size) noexcept {
  return offset <= size && field_size <= size - offset;
}

inline bool IsAlignedOffset(std::size_t offset,
                            std::size_t alignment) noexcept {
  return (offset % alignment) == 0;
}

inline bool ValidateU32Field(std::size_t ring_size,
                             std::size_t offset) noexcept {
  return IsAlignedOffset(offset, alignof(std::uint32_t)) &&
         OffsetFits(ring_size, offset, sizeof(std::uint32_t));
}

inline Status ValidateParams(const struct io_uring_params& params,
                             std::size_t* sq_ring_sz_out,
                             std::size_t* cq_ring_sz_out,
                             std::size_t* sqes_sz_out) {
  if (params.sq_entries == 0 || params.cq_entries == 0) {
    return Status::InvalidArgument(
        "io_uring_params sq_entries and cq_entries must be non-zero");
  }

  std::size_t sq_ring_sz = 0;
  std::size_t cq_ring_sz = 0;
  std::size_t sqes_sz = 0;

  if (!CheckedMulAdd(params.sq_off.array, params.sq_entries,
                     sizeof(std::uint32_t), &sq_ring_sz) ||
      !CheckedMulAdd(params.cq_off.cqes, params.cq_entries,
                     sizeof(struct io_uring_cqe), &cq_ring_sz) ||
      !CheckedMulAdd(0, params.sq_entries, sizeof(struct io_uring_sqe),
                     &sqes_sz)) {
    return Status::InvalidArgument("io_uring ring mapping size overflow");
  }

  const bool sq_ok =
      ValidateU32Field(sq_ring_sz, params.sq_off.head) &&
      ValidateU32Field(sq_ring_sz, params.sq_off.tail) &&
      ValidateU32Field(sq_ring_sz, params.sq_off.ring_mask) &&
      ValidateU32Field(sq_ring_sz, params.sq_off.ring_entries) &&
      ValidateU32Field(sq_ring_sz, params.sq_off.flags) &&
      ValidateU32Field(sq_ring_sz, params.sq_off.dropped) &&
      IsAlignedOffset(params.sq_off.array, alignof(std::uint32_t));
  if (!sq_ok) {
    return Status::InvalidArgument(
        "io_uring SQ ring offsets are out of bounds or misaligned");
  }

  const bool cq_ok =
      ValidateU32Field(cq_ring_sz, params.cq_off.head) &&
      ValidateU32Field(cq_ring_sz, params.cq_off.tail) &&
      ValidateU32Field(cq_ring_sz, params.cq_off.ring_mask) &&
      ValidateU32Field(cq_ring_sz, params.cq_off.ring_entries) &&
      ValidateU32Field(cq_ring_sz, params.cq_off.overflow) &&
      IsAlignedOffset(params.cq_off.cqes, alignof(struct io_uring_cqe));
  if (!cq_ok) {
    return Status::InvalidArgument(
        "io_uring CQ ring offsets are out of bounds or misaligned");
  }

  *sq_ring_sz_out = sq_ring_sz;
  *cq_ring_sz_out = cq_ring_sz;
  *sqes_sz_out = sqes_sz;
  return Status::Ok();
}

}  // namespace

RingMemory::~RingMemory() noexcept { Reset(); }

RingMemory::RingMemory(RingMemory&& other) noexcept {
  MoveFrom(std::move(other));
}

RingMemory& RingMemory::operator=(RingMemory&& other) noexcept {
  if (this != &other) {
    Reset();
    MoveFrom(std::move(other));
  }
  return *this;
}

void RingMemory::MoveFrom(RingMemory&& other) noexcept {
  ring_fd_ = other.ring_fd_;
  owns_fd_ = other.owns_fd_;
  single_mmap_ = other.single_mmap_;
  features_ = other.features_;

  sq_entries_ = other.sq_entries_;
  cq_entries_ = other.cq_entries_;
  sq_ring_mask_ = other.sq_ring_mask_;
  cq_ring_mask_ = other.cq_ring_mask_;

  sq_ptr_ = other.sq_ptr_;
  sq_ring_sz_ = other.sq_ring_sz_;

  cq_ptr_ = other.cq_ptr_;
  cq_ring_sz_ = other.cq_ring_sz_;

  sqes_ptr_ = other.sqes_ptr_;
  sqes_sz_ = other.sqes_sz_;

  sq_head_ = other.sq_head_;
  sq_tail_ = other.sq_tail_;
  sq_flags_ = other.sq_flags_;
  sq_dropped_ = other.sq_dropped_;
  sq_array_ = other.sq_array_;

  cq_head_ = other.cq_head_;
  cq_tail_ = other.cq_tail_;
  cq_overflow_ = other.cq_overflow_;
  cqes_ = other.cqes_;

  token_ = std::move(other.token_);
  hooks_ = other.hooks_;

  other.ring_fd_ = -1;
  other.owns_fd_ = false;
  other.single_mmap_ = false;
  other.features_ = 0;

  other.sq_entries_ = 0;
  other.cq_entries_ = 0;
  other.sq_ring_mask_ = 0;
  other.cq_ring_mask_ = 0;

  other.sq_ptr_ = nullptr;
  other.sq_ring_sz_ = 0;

  other.cq_ptr_ = nullptr;
  other.cq_ring_sz_ = 0;

  other.sqes_ptr_ = nullptr;
  other.sqes_sz_ = 0;

  other.sq_head_ = nullptr;
  other.sq_tail_ = nullptr;
  other.sq_flags_ = nullptr;
  other.sq_dropped_ = nullptr;
  other.sq_array_ = nullptr;

  other.cq_head_ = nullptr;
  other.cq_tail_ = nullptr;
  other.cq_overflow_ = nullptr;
  other.cqes_ = nullptr;

  other.hooks_ = RingMemoryHooks{};
}

void RingMemory::Reset() noexcept {
  // Mark the ring closing before unmapping memory or closing ring_fd so
  // concurrent/deferred registered-resource observers skip UNREGISTER.
  if (token_ != nullptr) {
    token_->MarkClosing();
  }

  MunmapFn munmap_fn = hooks_.munmap_fn != nullptr ? hooks_.munmap_fn : &::munmap;
  CloseFn close_fn = hooks_.close_fn != nullptr ? hooks_.close_fn : &::close;

  if (sqes_ptr_ != nullptr) {
    (void)munmap_fn(sqes_ptr_, sqes_sz_);
    sqes_ptr_ = nullptr;
    sqes_sz_ = 0;
  }

  if (!single_mmap_ && cq_ptr_ != nullptr && cq_ptr_ != sq_ptr_) {
    (void)munmap_fn(cq_ptr_, cq_ring_sz_);
  }
  cq_ptr_ = nullptr;
  cq_ring_sz_ = 0;

  if (sq_ptr_ != nullptr) {
    (void)munmap_fn(sq_ptr_, sq_ring_sz_);
    sq_ptr_ = nullptr;
    sq_ring_sz_ = 0;
  }

  if (owns_fd_ && ring_fd_ >= 0) {
    (void)close_fn(ring_fd_);
  }
  ring_fd_ = -1;
  owns_fd_ = false;
  single_mmap_ = false;
  features_ = 0;

  sq_entries_ = 0;
  cq_entries_ = 0;
  sq_ring_mask_ = 0;
  cq_ring_mask_ = 0;

  sq_head_ = nullptr;
  sq_tail_ = nullptr;
  sq_flags_ = nullptr;
  sq_dropped_ = nullptr;
  sq_array_ = nullptr;

  cq_head_ = nullptr;
  cq_tail_ = nullptr;
  cq_overflow_ = nullptr;
  cqes_ = nullptr;

  token_.reset();
  hooks_ = RingMemoryHooks{};
}

StatusOr<RingMemory> RingMemory::Map(int ring_fd,
                                     const struct io_uring_params& params,
                                     bool owns_fd) {
  return MapWithHooks(ring_fd, params, owns_fd, RingMemoryHooks{});
}

StatusOr<RingMemory> RingMemory::MapWithHooks(
    int ring_fd, const struct io_uring_params& params, bool owns_fd,
    const RingMemoryHooks& hooks) {
  if (hooks.mmap_fn == nullptr || hooks.munmap_fn == nullptr ||
      hooks.close_fn == nullptr) {
    if (owns_fd && ring_fd >= 0 && hooks.close_fn != nullptr) {
      (void)hooks.close_fn(ring_fd);
    }
    return Status::InvalidArgument("RingMemory hooks must not be null");
  }

  if (ring_fd < 0) {
    return ErrnoToStatus(EBADF, "RingMemory::Map");
  }

  // Own ring_fd immediately so any subsequent validation or mmap failure
  // cleans it up automatically via ~RingMemory().
  RingMemory mem;
  mem.ring_fd_ = ring_fd;
  mem.owns_fd_ = owns_fd;
  mem.hooks_ = hooks;

  std::size_t sq_ring_sz = 0;
  std::size_t cq_ring_sz = 0;
  std::size_t sqes_sz = 0;
  Status valid = ValidateParams(params, &sq_ring_sz, &cq_ring_sz, &sqes_sz);
  if (!valid.ok()) {
    return valid;
  }

  const bool single_mmap = (params.features & IORING_FEAT_SINGLE_MMAP) != 0;
  if (single_mmap) {
    sq_ring_sz = std::max(sq_ring_sz, cq_ring_sz);
    cq_ring_sz = sq_ring_sz;
  }

  mem.single_mmap_ = single_mmap;
  mem.features_ = params.features;
  mem.sq_entries_ = params.sq_entries;
  mem.cq_entries_ = params.cq_entries;

  constexpr int kProt = PROT_READ | PROT_WRITE;
  constexpr int kFlags = MAP_SHARED | MAP_POPULATE;

  errno = 0;
  void* sq_ptr =
      hooks.mmap_fn(nullptr, sq_ring_sz, kProt, kFlags, ring_fd,
                    static_cast<off_t>(IORING_OFF_SQ_RING));
  if (sq_ptr == MAP_FAILED) {
    const int err = errno != 0 ? errno : EIO;
    return ErrnoToStatus(err, "mmap(IORING_OFF_SQ_RING)");
  }
  mem.sq_ptr_ = sq_ptr;
  mem.sq_ring_sz_ = sq_ring_sz;

  if (single_mmap) {
    mem.cq_ptr_ = sq_ptr;
    mem.cq_ring_sz_ = sq_ring_sz;
  } else {
    errno = 0;
    void* cq_ptr =
        hooks.mmap_fn(nullptr, cq_ring_sz, kProt, kFlags, ring_fd,
                      static_cast<off_t>(IORING_OFF_CQ_RING));
    if (cq_ptr == MAP_FAILED) {
      const int err = errno != 0 ? errno : EIO;
      return ErrnoToStatus(err, "mmap(IORING_OFF_CQ_RING)");
    }
    mem.cq_ptr_ = cq_ptr;
    mem.cq_ring_sz_ = cq_ring_sz;
  }

  errno = 0;
  void* sqes_ptr =
      hooks.mmap_fn(nullptr, sqes_sz, kProt, kFlags, ring_fd,
                    static_cast<off_t>(IORING_OFF_SQES));
  if (sqes_ptr == MAP_FAILED) {
    const int err = errno != 0 ? errno : EIO;
    return ErrnoToStatus(err, "mmap(IORING_OFF_SQES)");
  }
  mem.sqes_ptr_ = static_cast<struct io_uring_sqe*>(sqes_ptr);
  mem.sqes_sz_ = sqes_sz;

  auto* sq_base = static_cast<std::uint8_t*>(mem.sq_ptr_);
  auto* cq_base = static_cast<std::uint8_t*>(mem.cq_ptr_);

  mem.sq_head_ =
      reinterpret_cast<std::uint32_t*>(sq_base + params.sq_off.head);
  mem.sq_tail_ =
      reinterpret_cast<std::uint32_t*>(sq_base + params.sq_off.tail);
  mem.sq_flags_ =
      reinterpret_cast<std::uint32_t*>(sq_base + params.sq_off.flags);
  mem.sq_dropped_ =
      reinterpret_cast<std::uint32_t*>(sq_base + params.sq_off.dropped);
  mem.sq_array_ =
      reinterpret_cast<std::uint32_t*>(sq_base + params.sq_off.array);

  const auto* sq_ring_entries_ptr =
      reinterpret_cast<const std::uint32_t*>(sq_base +
                                             params.sq_off.ring_entries);
  const auto* sq_ring_mask_ptr =
      reinterpret_cast<const std::uint32_t*>(sq_base + params.sq_off.ring_mask);
  const std::uint32_t mapped_sq_entries = AtomicLoadRelaxed(sq_ring_entries_ptr);
  if (mapped_sq_entries != params.sq_entries) {
    return Status::Error(StatusCode::kIoError,
                         "SQ ring mapped entries mismatch io_uring_params");
  }
  mem.sq_ring_mask_ = AtomicLoadRelaxed(sq_ring_mask_ptr);

  mem.cq_head_ =
      reinterpret_cast<std::uint32_t*>(cq_base + params.cq_off.head);
  mem.cq_tail_ =
      reinterpret_cast<std::uint32_t*>(cq_base + params.cq_off.tail);
  mem.cq_overflow_ =
      reinterpret_cast<std::uint32_t*>(cq_base + params.cq_off.overflow);
  mem.cqes_ =
      reinterpret_cast<struct io_uring_cqe*>(cq_base + params.cq_off.cqes);

  const auto* cq_ring_entries_ptr =
      reinterpret_cast<const std::uint32_t*>(cq_base +
                                             params.cq_off.ring_entries);
  const auto* cq_ring_mask_ptr =
      reinterpret_cast<const std::uint32_t*>(cq_base + params.cq_off.ring_mask);
  const std::uint32_t mapped_cq_entries = AtomicLoadRelaxed(cq_ring_entries_ptr);
  if (mapped_cq_entries != params.cq_entries) {
    return Status::Error(StatusCode::kIoError,
                         "CQ ring mapped entries mismatch io_uring_params");
  }
  mem.cq_ring_mask_ = AtomicLoadRelaxed(cq_ring_mask_ptr);

  mem.token_ = std::make_shared<RingToken>();
  return mem;
}

}  // namespace te::io_uring::detail
