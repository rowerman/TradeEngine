#include "te/io_uring/io_ring.h"

#include <linux/io_uring.h>

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <deque>
#include <limits>
#include <memory>
#include <utility>

#include "cqe_ops.h"
#include "io_ring_test_access.h"
#include "ring_access.h"
#include "ring_memory.h"
#include "sys_uring.h"

namespace te::io_uring {

// Verify every public RingFeature bit matches <linux/io_uring.h>.
static_assert(ToRingFeatureBits(RingFeature::kSingleMmap) ==
              IORING_FEAT_SINGLE_MMAP);
static_assert(ToRingFeatureBits(RingFeature::kNoDrop) == IORING_FEAT_NODROP);
static_assert(ToRingFeatureBits(RingFeature::kSubmitStable) ==
              IORING_FEAT_SUBMIT_STABLE);
static_assert(ToRingFeatureBits(RingFeature::kRwCurPos) ==
              IORING_FEAT_RW_CUR_POS);
static_assert(ToRingFeatureBits(RingFeature::kCurPersonality) ==
              IORING_FEAT_CUR_PERSONALITY);
static_assert(ToRingFeatureBits(RingFeature::kFastPoll) ==
              IORING_FEAT_FAST_POLL);
static_assert(ToRingFeatureBits(RingFeature::kPoll32Bits) ==
              IORING_FEAT_POLL_32BITS);
static_assert(ToRingFeatureBits(RingFeature::kSqPollNonFixed) ==
              IORING_FEAT_SQPOLL_NONFIXED);
static_assert(ToRingFeatureBits(RingFeature::kExtArg) == IORING_FEAT_EXT_ARG);
static_assert(ToRingFeatureBits(RingFeature::kNativeWorkers) ==
              IORING_FEAT_NATIVE_WORKERS);
static_assert(ToRingFeatureBits(RingFeature::kRsrcTags) ==
              IORING_FEAT_RSRC_TAGS);
static_assert(ToRingFeatureBits(RingFeature::kCqeSkip) ==
              IORING_FEAT_CQE_SKIP);
static_assert(ToRingFeatureBits(RingFeature::kLinkedFile) ==
              IORING_FEAT_LINKED_FILE);
static_assert(ToRingFeatureBits(RingFeature::kRegRegRing) ==
              IORING_FEAT_REG_REG_RING);

namespace {

inline constexpr std::int64_t kNsPerSec = 1000000000LL;

// Obtain the mmap'd SQ slot as te::io_uring::Sqe* via a byte pointer so this
// translation unit never accesses the slot through struct io_uring_sqe*.
Sqe* GetSqeSlot(detail::RingMemory& ring, std::uint32_t sq_idx) noexcept {
  auto* base = static_cast<std::uint8_t*>(static_cast<void*>(ring.sqes()));
  return reinterpret_cast<Sqe*>(base +
                                static_cast<std::size_t>(sq_idx) * sizeof(Sqe));
}

bool GetMonotonicNow(struct timespec* out) noexcept {
  return ::clock_gettime(CLOCK_MONOTONIC, out) == 0;
}

struct timespec AddDurationClamped(const struct timespec& base,
                                   std::chrono::nanoseconds dur) noexcept {
  if (dur.count() <= 0) {
    return base;
  }

  const std::int64_t add_sec = dur.count() / kNsPerSec;
  const std::int64_t add_nsec = dur.count() % kNsPerSec;

  struct timespec out = base;
  std::int64_t nsec = static_cast<std::int64_t>(out.tv_nsec) + add_nsec;
  std::int64_t carry = 0;
  if (nsec >= kNsPerSec) {
    nsec -= kNsPerSec;
    carry = 1;
  }

  constexpr std::int64_t kMaxTimeT =
      static_cast<std::int64_t>(std::numeric_limits<time_t>::max());
  const std::int64_t base_sec = static_cast<std::int64_t>(out.tv_sec);
  if (add_sec > kMaxTimeT - base_sec ||
      carry > kMaxTimeT - (base_sec + add_sec)) {
    out.tv_sec = std::numeric_limits<time_t>::max();
    out.tv_nsec = kNsPerSec - 1;
    return out;
  }

  out.tv_sec = static_cast<time_t>(base_sec + add_sec + carry);
  out.tv_nsec = static_cast<long>(nsec);
  return out;
}

bool TimespecReached(const struct timespec& now,
                     const struct timespec& deadline) noexcept {
  if (now.tv_sec != deadline.tv_sec) {
    return now.tv_sec > deadline.tv_sec;
  }
  return now.tv_nsec >= deadline.tv_nsec;
}

struct __kernel_timespec RemainingTimespec(
    const struct timespec& now, const struct timespec& deadline) noexcept {
  struct __kernel_timespec rem{};
  if (TimespecReached(now, deadline)) {
    rem.tv_sec = 0;
    rem.tv_nsec = 0;
    return rem;
  }

  std::int64_t sec =
      static_cast<std::int64_t>(deadline.tv_sec) - static_cast<std::int64_t>(now.tv_sec);
  std::int64_t nsec =
      static_cast<std::int64_t>(deadline.tv_nsec) - static_cast<std::int64_t>(now.tv_nsec);
  if (nsec < 0) {
    --sec;
    nsec += kNsPerSec;
  }
  rem.tv_sec = sec;
  rem.tv_nsec = static_cast<long long>(nsec);
  return rem;
}

Status ValidateOptions(const RingOptions& opts) {
  if (opts.entries == 0) {
    return Status::InvalidArgument("RingOptions::entries must be non-zero");
  }
  if (opts.enable_sqpoll && opts.enable_coop_taskrun) {
    return Status::InvalidArgument(
        "RingOptions: enable_sqpoll and enable_coop_taskrun are mutually "
        "exclusive");
  }
  if (opts.sq_thread_cpu >= 0 && !opts.enable_sqpoll) {
    return Status::InvalidArgument(
        "RingOptions: sq_thread_cpu >= 0 requires enable_sqpoll");
  }
  return Status::Ok();
}

}  // namespace

struct IoUring::Impl {
  detail::RingMemory ring;
  CapabilityProbe probe;

  std::uint32_t sqe_head = 0;
  std::uint32_t sqe_tail = 0;

  bool sqpoll_enabled = false;
  bool use_ext_arg = false;
  std::uint64_t enter_calls = 0;

  // Used only by the non-EXT_ARG fallback path to hide sentinel CQEs without
  // dropping or reordering user completions.
  std::deque<CqeView> stashed_cqes;

  // Kept in Impl rather than on SubmitAndWaitFallback's stack so the kernel
  // never holds a dangling pointer if an error leaves a timeout SQE in flight
  // or unsubmitted until a later submission or ring destruction.
  struct __kernel_timespec fallback_rem{};

  std::size_t TotalCqAvailable() const noexcept {
    return stashed_cqes.size() + detail::CqAvailable(ring);
  }

  std::uint32_t KernelWaitNr(std::uint32_t wait_nr) const noexcept {
    const std::size_t stashed = stashed_cqes.size();
    return wait_nr > stashed ? static_cast<std::uint32_t>(wait_nr - stashed)
                             : 0U;
  }

  std::uint32_t ReservedSqSlots() const noexcept {
    if (!use_ext_arg && ring.sq_entries() > 1) {
      return 1U;
    }
    return 0U;
  }

  Sqe* AcquireSqe(std::uint32_t reserved_slots) noexcept {
    const std::uint32_t head = ring.LoadSqHead();  // __ATOMIC_ACQUIRE
    const std::uint32_t in_use = static_cast<std::uint32_t>(sqe_tail - head);
    const std::uint32_t entries = ring.sq_entries();
    const std::uint32_t usable =
        entries > reserved_slots ? entries - reserved_slots : 0U;
    if (in_use >= usable) {
      return nullptr;
    }

    const std::uint32_t sq_idx = sqe_tail & ring.sq_ring_mask();
    ++sqe_tail;

    Sqe* sqe = GetSqeSlot(ring, sq_idx);
    std::memset(sqe, 0, sizeof(Sqe));
    return sqe;
  }

  int Enter(std::uint32_t to_submit, std::uint32_t min_complete,
            std::uint32_t flags, const void* arg = nullptr,
            std::size_t arg_sz = 0) noexcept {
    ++enter_calls;
    return detail::IoUringEnter(ring.ring_fd(), to_submit, min_complete, flags,
                                arg, arg_sz);
  }

  // Publishes pending SQEs in strict order:
  //   1) store sq.array[tail & mask] with __ATOMIC_RELAXED
  //   2) store sq.tail with __ATOMIC_RELEASE
  // In SQPOLL mode SqPollNeedsWakeup() then performs the mandatory
  // seq_cst fence + relaxed sq.flags load before any wakeup decision.
  std::uint32_t FlushSq() noexcept {
    const std::uint32_t to_submit =
        static_cast<std::uint32_t>(sqe_tail - sqe_head);
    if (to_submit == 0) {
      return 0;
    }

    const std::uint32_t mask = ring.sq_ring_mask();
    std::uint32_t ktail = ring.LoadSqTail();
    std::uint32_t idx = sqe_head;
    for (std::uint32_t i = 0; i < to_submit; ++i) {
      ring.StoreSqArrayEntry(ktail & mask, idx & mask);  // __ATOMIC_RELAXED
      ++ktail;
      ++idx;
    }

    sqe_head = sqe_tail;
    ring.StoreSqTail(ktail);  // __ATOMIC_RELEASE
    return to_submit;
  }

  bool SqPollNeedsWakeup() const noexcept {
    if (!sqpoll_enabled) {
      return false;
    }
    // Mandatory Store-Load barrier after store(sq.tail, release) and before
    // load(sq.flags, relaxed) to prevent lost SQPOLL wakeups on x86-64.
    std::atomic_thread_fence(std::memory_order_seq_cst);
    return (ring.LoadSqFlags() & IORING_SQ_NEED_WAKEUP) != 0;
  }

  std::uint32_t PendingKernelSq() const noexcept {
    return static_cast<std::uint32_t>(ring.LoadSqTail() - ring.LoadSqHead());
  }

  StatusOr<int> SubmitSq(std::uint32_t to_submit) {
    if (sqpoll_enabled) {
      if (!SqPollNeedsWakeup()) {
        return static_cast<int>(to_submit);
      }
      int ret = -EINTR;
      while (ret == -EINTR) {
        ret = Enter(to_submit, 0, IORING_ENTER_SQ_WAKEUP, nullptr, 0);
      }
      if (ret < 0) {
        return detail::ErrnoToStatus(ret, "io_uring_enter(SQ_WAKEUP)");
      }
      return static_cast<int>(to_submit);
    }

    if (to_submit == 0) {
      return 0;
    }

    std::uint32_t remaining = to_submit;
    int submitted_total = 0;
    while (remaining > 0) {
      const int ret = Enter(remaining, 0, 0, nullptr, 0);
      if (ret < 0) {
        if (ret == -EINTR) {
          const std::uint32_t pending =
              std::min(remaining, PendingKernelSq());
          submitted_total += static_cast<int>(remaining - pending);
          remaining = pending;
          continue;
        }
        return detail::ErrnoToStatus(ret, "io_uring_enter(SUBMIT)");
      }
      submitted_total += ret;
      break;
    }
    return submitted_total;
  }

  StatusOr<int> SubmitAndWaitInfinite(std::uint32_t to_submit,
                                      std::uint32_t wait_nr) {
    if (wait_nr == 0) {
      return SubmitSq(to_submit);
    }

    const std::size_t avail = TotalCqAvailable();
    if (avail >= wait_nr) {
      return SubmitSq(to_submit);
    }

    std::uint32_t cur_to_submit = to_submit;
    int submitted_total = 0;

    for (;;) {
      const std::uint32_t kernel_wait_nr = KernelWaitNr(wait_nr);
      if (kernel_wait_nr == 0) {
        if (cur_to_submit > 0) {
          StatusOr<int> sub = SubmitSq(cur_to_submit);
          if (!sub.ok()) {
            return sub;
          }
          submitted_total += *sub;
        }
        return submitted_total;
      }

      std::uint32_t flags = IORING_ENTER_GETEVENTS;
      if (sqpoll_enabled && SqPollNeedsWakeup()) {
        flags |= IORING_ENTER_SQ_WAKEUP;
      }

      const int ret =
          Enter(cur_to_submit, kernel_wait_nr, flags, nullptr, 0);
      if (ret < 0) {
        if (ret == -EINTR) {
          if (cur_to_submit > 0 && !sqpoll_enabled) {
            const std::uint32_t pending =
                std::min(cur_to_submit, PendingKernelSq());
            submitted_total += static_cast<int>(cur_to_submit - pending);
            cur_to_submit = pending;
          }
          if (TotalCqAvailable() >= wait_nr) {
            if (cur_to_submit > 0) {
              StatusOr<int> sub = SubmitSq(cur_to_submit);
              if (!sub.ok()) {
                return sub;
              }
              submitted_total += *sub;
            }
            return submitted_total;
          }
          continue;
        }
        return detail::ErrnoToStatus(ret, "io_uring_enter(WAIT)");
      }

      submitted_total += ret;
      if (cur_to_submit > 0 && TotalCqAvailable() < wait_nr &&
          (ring.LoadSqFlags() & IORING_SQ_CQ_OVERFLOW) == 0) {
        const std::uint32_t pending =
            sqpoll_enabled ? 0U : std::min(cur_to_submit, PendingKernelSq());
        cur_to_submit = pending;
        continue;
      }
      return submitted_total;
    }
  }

  StatusOr<int> SubmitAndWaitExtArg(std::uint32_t to_submit,
                                    std::uint32_t wait_nr,
                                    const struct timespec& deadline) {
#ifdef IORING_ENTER_EXT_ARG
    std::uint32_t cur_to_submit = to_submit;
    int submitted_total = 0;

    for (;;) {
      struct timespec now{};
      if (!GetMonotonicNow(&now)) {
        return detail::ErrnoToStatus(errno, "clock_gettime(CLOCK_MONOTONIC)");
      }

      if (TotalCqAvailable() >= wait_nr) {
        if (cur_to_submit > 0) {
          StatusOr<int> sub = SubmitSq(cur_to_submit);
          if (!sub.ok()) {
            return sub;
          }
          submitted_total += *sub;
        }
        return submitted_total;
      }

      const bool expired = TimespecReached(now, deadline);
      if (expired) {
        if (cur_to_submit > 0) {
          StatusOr<int> sub = SubmitSq(cur_to_submit);
          if (!sub.ok()) {
            return sub;
          }
          submitted_total += *sub;
        }
        if (TotalCqAvailable() >= wait_nr) {
          return submitted_total;
        }
        return detail::ErrnoToStatus(ETIME, "SubmitAndWait");
      }

      const std::uint32_t kernel_wait_nr = KernelWaitNr(wait_nr);
      struct __kernel_timespec rem = RemainingTimespec(now, deadline);
      struct io_uring_getevents_arg arg{};
      arg.ts = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&rem));

      std::uint32_t flags = IORING_ENTER_GETEVENTS | IORING_ENTER_EXT_ARG;
      if (sqpoll_enabled && SqPollNeedsWakeup()) {
        flags |= IORING_ENTER_SQ_WAKEUP;
      }

      const int ret = Enter(cur_to_submit, kernel_wait_nr, flags, &arg,
                            sizeof(arg));
      if (ret < 0) {
        if (ret == -EINTR) {
          if (cur_to_submit > 0 && !sqpoll_enabled) {
            const std::uint32_t pending =
                std::min(cur_to_submit, PendingKernelSq());
            submitted_total += static_cast<int>(cur_to_submit - pending);
            cur_to_submit = pending;
          }
          continue;
        }
        if (ret == -ETIME) {
          if (TotalCqAvailable() >= wait_nr) {
            return submitted_total;
          }
          return detail::ErrnoToStatus(ETIME, "SubmitAndWait");
        }
        return detail::ErrnoToStatus(ret, "io_uring_enter(EXT_ARG)");
      }

      submitted_total += ret;
      // On Linux io_uring_enter, if cur_to_submit > 0 and wait expires with
      // submitted > 0, the kernel can return `submitted` instead of -ETIME.
      if (cur_to_submit > 0 && TotalCqAvailable() < wait_nr &&
          (ring.LoadSqFlags() & IORING_SQ_CQ_OVERFLOW) == 0) {
        cur_to_submit =
            sqpoll_enabled ? 0U : std::min(cur_to_submit, PendingKernelSq());
        continue;
      }
      return submitted_total;
    }
#else
    return SubmitAndWaitFallback(to_submit, wait_nr, deadline);
#endif
  }

  // Drains all currently visible kernel CQEs, swallowing timeout/cancel
  // sentinel CQEs and stashing user CQEs in order so sentinel cleanup never
  // loses or reorders user completions. Advances the CQ head only by entries
  // actually processed even if stashed_cqes.push_back throws.
  void DrainAndClassify(bool* timeout_in_flight, bool* cancel_in_flight) {
    CqeView buf[32];
    for (;;) {
      const std::size_t n = detail::PeekBatchCqe(ring, buf, 32);
      if (n == 0) {
        break;
      }
      std::size_t consumed = 0;
      try {
        for (std::size_t i = 0; i < n; ++i) {
          const std::uint64_t ud = buf[i].user_data();
          if (ud == kTimeoutSentinelUserData) {
            *timeout_in_flight = false;
          } else if (ud == kCancelSentinelUserData) {
            *cancel_in_flight = false;
          } else {
            stashed_cqes.push_back(buf[i]);
          }
          ++consumed;
        }
      } catch (...) {
        if (consumed > 0) {
          detail::CqAdvance(ring, consumed);
        }
        throw;
      }
      detail::CqAdvance(ring, consumed);
    }
  }

  Status CancelAndDrainSentinels(bool* timeout_in_flight,
                                 bool* cancel_in_flight) {
    DrainAndClassify(timeout_in_flight, cancel_in_flight);
    if (*timeout_in_flight && !*cancel_in_flight) {
      // Wait briefly if SQ ring has no free slot yet (e.g. sq_entries == 1
      // before kernel consumed the timeout SQE).
      Sqe* cancel_sqe = AcquireSqe(0);
      while (cancel_sqe == nullptr) {
        (void)detail::FlushCqOverflow(ring);
        DrainAndClassify(timeout_in_flight, cancel_in_flight);
        if (!*timeout_in_flight) {
          break;
        }
        std::uint32_t flags = IORING_ENTER_GETEVENTS;
        if (sqpoll_enabled && SqPollNeedsWakeup()) {
          flags |= IORING_ENTER_SQ_WAKEUP;
        }
        const int r = Enter(0, 1, flags, nullptr, 0);
        if (r < 0 && r != -EINTR) {
          return detail::ErrnoToStatus(r, "io_uring_enter(CANCEL_WAIT)");
        }
        DrainAndClassify(timeout_in_flight, cancel_in_flight);
        if (!*timeout_in_flight) {
          break;
        }
        cancel_sqe = AcquireSqe(0);
      }

      if (*timeout_in_flight && cancel_sqe != nullptr) {
        SqeBuilder(cancel_sqe)
            .SetOpcode(Opcode::kAsyncCancel)
            .SetAddr(kTimeoutSentinelUserData)
            .SetUserData(kCancelSentinelUserData);
        const std::uint32_t n = FlushSq();
        *cancel_in_flight = true;
        StatusOr<int> sub = SubmitSq(n);
        if (!sub.ok()) {
          return sub.status();
        }
      }
    }

    while (*timeout_in_flight || *cancel_in_flight) {
      (void)detail::FlushCqOverflow(ring);
      DrainAndClassify(timeout_in_flight, cancel_in_flight);
      if (!*timeout_in_flight && !*cancel_in_flight) {
        break;
      }
      std::uint32_t flags = IORING_ENTER_GETEVENTS;
      if (sqpoll_enabled && SqPollNeedsWakeup()) {
        flags |= IORING_ENTER_SQ_WAKEUP;
      }
      const int ret = Enter(0, 1, flags, nullptr, 0);
      if (ret < 0 && ret != -EINTR) {
        return detail::ErrnoToStatus(ret, "io_uring_enter(DRAIN_SENTINEL)");
      }
      DrainAndClassify(timeout_in_flight, cancel_in_flight);
    }
    return Status::Ok();
  }

  StatusOr<int> SubmitAndWaitFallback(std::uint32_t to_submit,
                                      std::uint32_t wait_nr,
                                      const struct timespec& deadline) {
    int submitted_total = 0;
    bool timeout_in_flight = false;
    bool cancel_in_flight = false;

    // Drain any ready user CQEs first so `need` accurately reflects remaining.
    DrainAndClassify(&timeout_in_flight, &cancel_in_flight);
    if (stashed_cqes.size() >= wait_nr) {
      if (to_submit > 0) {
        StatusOr<int> sub = SubmitSq(to_submit);
        if (!sub.ok()) {
          return sub;
        }
        submitted_total += *sub;
      }
      return submitted_total;
    }

    // Check deadline before arming a timeout SQE.
    struct timespec now{};
    if (!GetMonotonicNow(&now)) {
      return detail::ErrnoToStatus(errno, "clock_gettime(CLOCK_MONOTONIC)");
    }
    if (TimespecReached(now, deadline)) {
      if (to_submit > 0) {
        StatusOr<int> sub = SubmitSq(to_submit);
        if (!sub.ok()) {
          return sub;
        }
        submitted_total += *sub;
      }
      DrainAndClassify(&timeout_in_flight, &cancel_in_flight);
      if (TotalCqAvailable() >= wait_nr) {
        return submitted_total;
      }
      return detail::ErrnoToStatus(ETIME, "SubmitAndWait");
    }

    // Store timeout relative duration in Impl so its address stays valid even
    // if an error return leaves the timeout SQE pending or in flight.
    fallback_rem = RemainingTimespec(now, deadline);
    std::uint32_t cur_to_submit = to_submit;

    // If sq_entries == 1 and the single slot is currently occupied by a user
    // SQE, flush it first to free a slot for the sentinel timeout SQE.
    Sqe* ts_sqe = AcquireSqe(0);
    if (ts_sqe == nullptr) {
      if (cur_to_submit > 0) {
        StatusOr<int> sub = SubmitSq(cur_to_submit);
        if (!sub.ok()) {
          return sub;
        }
        submitted_total += *sub;
        cur_to_submit = 0;
      }
      ts_sqe = AcquireSqe(0);
      if (ts_sqe == nullptr) {
        return Status::Error(StatusCode::kResourceExhausted,
                             "No SQ slot available for fallback timeout");
      }
    }

    const std::uint32_t need =
        static_cast<std::uint32_t>(wait_nr - stashed_cqes.size());
    SqeBuilder(ts_sqe)
        .SetOpcode(Opcode::kTimeout)
        .SetLen(1)
        .SetAddr(&fallback_rem)
        .SetOffset(need)
        .SetUserData(kTimeoutSentinelUserData);
    cur_to_submit += FlushSq();
    // In SQPOLL mode the kernel thread may consume the timeout SQE as soon as
    // FlushSq publishes sq.tail. In non-SQPOLL mode, only mark it in flight
    // once io_uring_enter actually consumes all SQEs including this tail entry.
    timeout_in_flight = sqpoll_enabled;

    while (timeout_in_flight || cur_to_submit > 0) {
      std::uint32_t flags = IORING_ENTER_GETEVENTS;
      if (sqpoll_enabled && SqPollNeedsWakeup()) {
        flags |= IORING_ENTER_SQ_WAKEUP;
      }
      const std::uint32_t min_complete =
          (cur_to_submit > 0 && stashed_cqes.size() >= wait_nr) ? 0U : 1U;

      const int ret =
          Enter(cur_to_submit, min_complete, flags, nullptr, 0);
      if (cur_to_submit > 0) {
        if (sqpoll_enabled) {
          if (ret >= 0) {
            submitted_total += ret;
            cur_to_submit = 0;
          }
        } else {
          const std::uint32_t pending =
              std::min(cur_to_submit, PendingKernelSq());
          const std::uint32_t consumed = cur_to_submit - pending;
          submitted_total += static_cast<int>(consumed);
          cur_to_submit = pending;
          if (cur_to_submit == 0) {
            timeout_in_flight = true;
          }
        }
      }

      if (ret < 0 && ret != -EINTR) {
        if (timeout_in_flight) {
          Status cleanup =
              CancelAndDrainSentinels(&timeout_in_flight, &cancel_in_flight);
          (void)cleanup;
        }
        return detail::ErrnoToStatus(ret, "io_uring_enter(TIMEOUT_FALLBACK)");
      }

      (void)detail::FlushCqOverflow(ring);
      DrainAndClassify(&timeout_in_flight, &cancel_in_flight);

      if (cur_to_submit == 0 && stashed_cqes.size() >= wait_nr) {
        break;
      }

      if (!GetMonotonicNow(&now)) {
        if (timeout_in_flight) {
          Status cleanup =
              CancelAndDrainSentinels(&timeout_in_flight, &cancel_in_flight);
          (void)cleanup;
        }
        return detail::ErrnoToStatus(errno, "clock_gettime(CLOCK_MONOTONIC)");
      }
      if (cur_to_submit == 0 && TimespecReached(now, deadline)) {
        break;
      }
    }

    if (timeout_in_flight || cancel_in_flight) {
      Status cleanup =
          CancelAndDrainSentinels(&timeout_in_flight, &cancel_in_flight);
      if (!cleanup.ok()) {
        return cleanup;
      }
    }

    // Do not count the internal sentinel SQE in the returned submitted count.
    if (submitted_total > static_cast<int>(to_submit)) {
      submitted_total = static_cast<int>(to_submit);
    }

    if (stashed_cqes.size() >= wait_nr) {
      return submitted_total;
    }
    return detail::ErrnoToStatus(ETIME, "SubmitAndWait");
  }
};

IoUring::IoUring(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

IoUring::~IoUring() noexcept = default;

StatusOr<std::unique_ptr<IoUring>> IoUring::Create(const RingOptions& opts) {
  Status valid = ValidateOptions(opts);
  if (!valid.ok()) {
    return valid;
  }

  struct io_uring_params params{};
  if (opts.cq_entries > 0) {
    params.flags |= IORING_SETUP_CQSIZE;
    params.cq_entries = opts.cq_entries;
  }
  if (opts.enable_sqpoll) {
    params.flags |= IORING_SETUP_SQPOLL;
    params.sq_thread_idle = opts.sq_thread_idle_ms;
    if (opts.sq_thread_cpu >= 0) {
      params.flags |= IORING_SETUP_SQ_AFF;
      params.sq_thread_cpu = static_cast<std::uint32_t>(opts.sq_thread_cpu);
    }
  }
  if (opts.enable_single_issuer) {
#ifdef IORING_SETUP_SINGLE_ISSUER
    params.flags |= IORING_SETUP_SINGLE_ISSUER;
#else
    return Status::NotSupported(
        "IORING_SETUP_SINGLE_ISSUER not supported by build headers");
#endif
  }
  if (opts.enable_coop_taskrun) {
#ifdef IORING_SETUP_COOP_TASKRUN
    params.flags |= IORING_SETUP_COOP_TASKRUN;
#else
    return Status::NotSupported(
        "IORING_SETUP_COOP_TASKRUN not supported by build headers");
#endif
  }

  const int ring_fd = detail::IoUringSetup(opts.entries, &params);
  if (ring_fd < 0) {
    return detail::ErrnoToStatus(ring_fd, "io_uring_setup");
  }

  StatusOr<detail::RingMemory> ring_or =
      detail::RingMemory::Map(ring_fd, params, /*owns_fd=*/true);
  if (!ring_or.ok()) {
    return ring_or.status();
  }

  StatusOr<CapabilityProbe> probe_or =
      CapabilityProbe::ProbeFd(ring_or->ring_fd());
  if (!probe_or.ok()) {
    return probe_or.status();
  }

  auto impl = std::make_unique<Impl>();
  impl->ring = std::move(*ring_or);
  impl->probe = std::move(*probe_or);
  impl->sqe_head = impl->ring.LoadSqTail();
  impl->sqe_tail = impl->sqe_head;
  impl->sqpoll_enabled = opts.enable_sqpoll;
  impl->use_ext_arg = impl->ring.has_ext_arg();

  return std::unique_ptr<IoUring>(new IoUring(std::move(impl)));
}

bool IoUring::SupportsOpcode(Opcode op) const noexcept {
  return impl_ != nullptr && impl_->probe.SupportsOpcode(op);
}

bool IoUring::SupportsFeature(std::uint32_t feature_bit) const noexcept {
  if (impl_ == nullptr || feature_bit == 0) {
    return false;
  }
  return (impl_->ring.features() & feature_bit) == feature_bit;
}

Sqe* IoUring::GetSqe() noexcept {
  if (impl_ == nullptr) {
    return nullptr;
  }
  return impl_->AcquireSqe(impl_->ReservedSqSlots());
}

StatusOr<int> IoUring::Submit() {
  if (impl_ == nullptr) {
    return Status::InvalidArgument("IoUring is not initialized");
  }
  const std::uint32_t flushed = impl_->FlushSq();
  const std::uint32_t to_submit =
      impl_->sqpoll_enabled ? flushed : impl_->PendingKernelSq();
  return impl_->SubmitSq(to_submit);
}

StatusOr<int> IoUring::SubmitAndWait(std::uint32_t wait_nr,
                                     std::chrono::nanoseconds timeout) {
  if (impl_ == nullptr) {
    return Status::InvalidArgument("IoUring is not initialized");
  }

  const std::uint32_t flushed = impl_->FlushSq();
  const std::uint32_t to_submit =
      impl_->sqpoll_enabled ? flushed : impl_->PendingKernelSq();

  // Non-blocking path: submit pending entries and return without waiting.
  if (timeout.count() == 0 || wait_nr == 0) {
    return impl_->SubmitSq(to_submit);
  }

  // Infinite wait path.
  if (timeout.count() < 0) {
    return impl_->SubmitAndWaitInfinite(to_submit, wait_nr);
  }

  // Convert relative positive timeout into a CLOCK_MONOTONIC absolute deadline
  // once before entering any retry loop so EINTR never resets the budget.
  struct timespec now{};
  if (!GetMonotonicNow(&now)) {
    return detail::ErrnoToStatus(errno, "clock_gettime(CLOCK_MONOTONIC)");
  }
  const struct timespec deadline = AddDurationClamped(now, timeout);

  if (impl_->use_ext_arg) {
    return impl_->SubmitAndWaitExtArg(to_submit, wait_nr, deadline);
  }
  return impl_->SubmitAndWaitFallback(to_submit, wait_nr, deadline);
}

std::size_t IoUring::PeekBatchCqe(CqeView* out, std::size_t max_count) noexcept {
  if (impl_ == nullptr || out == nullptr || max_count == 0) {
    return 0;
  }

  std::size_t copied = 0;
  if (!impl_->stashed_cqes.empty()) {
    const std::size_t from_stash =
        std::min(max_count, impl_->stashed_cqes.size());
    for (std::size_t i = 0; i < from_stash; ++i) {
      out[i] = impl_->stashed_cqes[i];
    }
    copied = from_stash;
  }

  if (copied < max_count) {
    copied +=
        detail::PeekBatchCqe(impl_->ring, out + copied, max_count - copied);
  }
  return copied;
}

void IoUring::CqAdvance(std::size_t count) noexcept {
  if (impl_ == nullptr || count == 0) {
    return;
  }

  std::size_t remaining = count;
  if (!impl_->stashed_cqes.empty()) {
    const std::size_t from_stash =
        std::min(remaining, impl_->stashed_cqes.size());
    for (std::size_t i = 0; i < from_stash; ++i) {
      impl_->stashed_cqes.pop_front();
    }
    remaining -= from_stash;
  }

  if (remaining > 0) {
    detail::CqAdvance(impl_->ring, remaining);
  }
}

Status IoUring::FlushCqOverflow() {
  if (impl_ == nullptr) {
    return Status::InvalidArgument("IoUring is not initialized");
  }
  return detail::FlushCqOverflow(impl_->ring);
}

int IoUring::ring_fd() const noexcept {
  return impl_ != nullptr ? impl_->ring.ring_fd() : -1;
}

std::uint32_t IoUring::sq_entries() const noexcept {
  return impl_ != nullptr ? impl_->ring.sq_entries() : 0;
}

std::uint32_t IoUring::cq_entries() const noexcept {
  return impl_ != nullptr ? impl_->ring.cq_entries() : 0;
}

std::uint32_t IoUring::sq_dropped() const noexcept {
  return impl_ != nullptr ? impl_->ring.LoadSqDropped() : 0;
}

std::uint32_t IoUring::cq_overflow() const noexcept {
  return impl_ != nullptr ? impl_->ring.LoadCqOverflow() : 0;
}

bool IoUring::has_ext_arg() const noexcept {
  return impl_ != nullptr && impl_->ring.has_ext_arg();
}

bool IoUring::has_nodrop() const noexcept {
  return impl_ != nullptr && impl_->ring.has_nodrop();
}

bool IoUring::is_single_mmap() const noexcept {
  return impl_ != nullptr && impl_->ring.is_single_mmap();
}

namespace detail {

void IoUringTestAccess::SetUseExtArg(IoUring& ring, bool use_ext_arg) noexcept {
  if (ring.impl_ != nullptr) {
    ring.impl_->use_ext_arg = use_ext_arg;
  }
}

std::size_t IoUringTestAccess::StashedCqeCount(const IoUring& ring) noexcept {
  return ring.impl_ != nullptr ? ring.impl_->stashed_cqes.size() : 0;
}

void IoUringTestAccess::PushStashedCqe(IoUring& ring, const CqeView& cqe) {
  if (ring.impl_ != nullptr) {
    ring.impl_->stashed_cqes.push_back(cqe);
  }
}

bool IoUringTestAccess::SqPollNeedsWakeup(const IoUring& ring) noexcept {
  return ring.impl_ != nullptr && ring.impl_->SqPollNeedsWakeup();
}

std::uint64_t IoUringTestAccess::EnterCallCount(
    const IoUring& ring) noexcept {
  return ring.impl_ != nullptr ? ring.impl_->enter_calls : 0;
}

void IoUringTestAccess::ResetEnterCallCount(IoUring& ring) noexcept {
  if (ring.impl_ != nullptr) {
    ring.impl_->enter_calls = 0;
  }
}

std::weak_ptr<RingToken> RingAccess::GetToken(const IoUring& ring) noexcept {
  if (ring.impl_ == nullptr) {
    return {};
  }
  return ring.impl_->ring.weak_token();
}

int RingAccess::GetRingFd(const IoUring& ring) noexcept {
  if (ring.impl_ == nullptr) {
    return -1;
  }
  return ring.impl_->ring.ring_fd();
}

}  // namespace detail

}  // namespace te::io_uring