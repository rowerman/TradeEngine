#ifndef TE_IO_URING_IO_RING_H_
#define TE_IO_URING_IO_RING_H_

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>

#include "te/io_uring/cqe.h"
#include "te/io_uring/opcodes.h"
#include "te/io_uring/probe.h"
#include "te/io_uring/sqe.h"
#include "te/io_uring/status.h"

namespace te::io_uring {

// Public, kernel-header-independent feature bits matching Linux IORING_FEAT_*.
// Exact values are verified via static_assert in src/io_ring.cc.
enum class RingFeature : std::uint32_t {
  kNone = 0,
  kSingleMmap = 1U << 0,
  kNoDrop = 1U << 1,
  kSubmitStable = 1U << 2,
  kRwCurPos = 1U << 3,
  kCurPersonality = 1U << 4,
  kFastPoll = 1U << 5,
  kPoll32Bits = 1U << 6,
  kSqPollNonFixed = 1U << 7,
  kExtArg = 1U << 8,
  kNativeWorkers = 1U << 9,
  kRsrcTags = 1U << 10,
  kCqeSkip = 1U << 11,
  kLinkedFile = 1U << 12,
  kRegRegRing = 1U << 13,
};

constexpr std::uint32_t ToRingFeatureBits(RingFeature feature) noexcept {
  return static_cast<std::uint32_t>(feature);
}

// Reserved user_data values used internally by SubmitAndWait when
// IORING_FEAT_EXT_ARG is unavailable (IORING_OP_TIMEOUT + ASYNC_CANCEL
// fallback path). Callers should avoid assigning these values to user SQEs.
inline constexpr std::uint64_t kTimeoutSentinelUserData =
    0xFFFFFFFFFFFFFFFEULL;
inline constexpr std::uint64_t kCancelSentinelUserData =
    0xFFFFFFFFFFFFFFFDULL;

struct RingOptions {
  std::uint32_t entries = 256;
  // 0 uses kernel default (2 * entries); > 0 sets IORING_SETUP_CQSIZE.
  std::uint32_t cq_entries = 0;
  bool enable_sqpoll = false;
  std::uint32_t sq_thread_idle_ms = 20;
  // >= 0 requires enable_sqpoll == true and sets IORING_SETUP_SQ_AFF.
  std::int32_t sq_thread_cpu = -1;
  // Binds the ring to the creating thread (single issuer optimization).
  bool enable_single_issuer = false;
  // Mutually exclusive with enable_sqpoll; Create() rejects both together.
  bool enable_coop_taskrun = false;
};

namespace detail {
struct IoUringTestAccess;
struct RingAccess;
}  // namespace detail

class IoUring {
 public:
  // Validates options, creates and maps the io_uring instance, and probes
  // supported opcodes on the ring fd.
  static StatusOr<std::unique_ptr<IoUring>> Create(const RingOptions& opts);

  ~IoUring() noexcept;

  IoUring(const IoUring&) = delete;
  IoUring& operator=(const IoUring&) = delete;
  IoUring(IoUring&&) = delete;
  IoUring& operator=(IoUring&&) = delete;

  bool SupportsOpcode(Opcode op) const noexcept;
  bool SupportsFeature(std::uint32_t feature_bit) const noexcept;
  bool SupportsFeature(RingFeature feature) const noexcept {
    return SupportsFeature(ToRingFeatureBits(feature));
  }

  // Returns a zeroed SQE slot ready for filling, or nullptr when the SQ is
  // full. When IORING_FEAT_EXT_ARG is unavailable and sq_entries() > 1, 1 SQ
  // slot is reserved internally for the fallback SubmitAndWait timeout path.
  Sqe* GetSqe() noexcept;

  // Publishes pending SQEs to the kernel and submits them.
  // In SQPOLL mode, wakes the SQPOLL thread only when IORING_SQ_NEED_WAKEUP is
  // set after a full seq_cst fence.
  StatusOr<int> Submit();

  // Submits pending SQEs and waits until at least `wait_nr` CQEs are available
  // or `timeout` expires.
  // - timeout < 0: wait indefinitely until `wait_nr` completions arrive.
  // - timeout == 0: submit pending entries and return without blocking.
  // - timeout > 0: convert to a CLOCK_MONOTONIC absolute deadline before any
  //   retry loop so EINTR never resets the timeout budget; returns
  //   StatusCode::kTimedOut if the deadline expires before `wait_nr` CQEs are
  //   available.
  // Prefers IORING_FEAT_EXT_ARG and falls back to IORING_OP_TIMEOUT +
  // sentinel cancellation when unavailable.
  StatusOr<int> SubmitAndWait(
      std::uint32_t wait_nr,
      std::chrono::nanoseconds timeout = std::chrono::nanoseconds{-1});

  // Copies up to `max_count` ready CQEs into `out` without advancing cq.head.
  std::size_t PeekBatchCqe(CqeView* out, std::size_t max_count) noexcept;

  // Advances the completion cursor by `count` entries.
  void CqAdvance(std::size_t count) noexcept;

  // Flushes kernel CQ overflow entries into the CQ ring when
  // IORING_SQ_CQ_OVERFLOW is set and the CQ ring has free capacity.
  Status FlushCqOverflow();

  int ring_fd() const noexcept;
  std::uint32_t sq_entries() const noexcept;
  std::uint32_t cq_entries() const noexcept;
  std::uint32_t sq_dropped() const noexcept;
  std::uint32_t cq_overflow() const noexcept;

  bool has_ext_arg() const noexcept;
  bool has_nodrop() const noexcept;
  bool is_single_mmap() const noexcept;

 private:
  struct Impl;
  friend struct detail::IoUringTestAccess;
  friend struct detail::RingAccess;

  explicit IoUring(std::unique_ptr<Impl> impl) noexcept;

  std::unique_ptr<Impl> impl_;
};

}  // namespace te::io_uring

#endif  // TE_IO_URING_IO_RING_H_