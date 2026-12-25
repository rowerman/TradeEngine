#include "te/io_uring/io_ring.h"

// Verify public header does not leak <linux/io_uring.h> or IORING_* macros.
#if defined(LINUX_IO_URING_H) || defined(IORING_SETUP_SQPOLL) ||             \
    defined(IORING_SETUP_SQ_AFF) || defined(IORING_SETUP_CQSIZE) ||          \
    defined(IORING_SETUP_COOP_TASKRUN) ||                                    \
    defined(IORING_SETUP_SINGLE_ISSUER) || defined(IORING_FEAT_EXT_ARG) ||   \
    defined(IORING_FEAT_NODROP) || defined(IORING_FEAT_SINGLE_MMAP) ||       \
    defined(IORING_ENTER_EXT_ARG) || defined(IORING_ENTER_GETEVENTS) ||      \
    defined(IORING_ENTER_SQ_WAKEUP) || defined(IORING_SQ_NEED_WAKEUP) ||     \
    defined(IORING_SQ_CQ_OVERFLOW) || defined(IOSQE_IO_LINK)
#error "Public te/io_uring/io_ring.h must not leak <linux/io_uring.h> macros"
#endif

#include <sys/time.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <memory>
#include <vector>

#include "io_ring_test_access.h"

#define TE_CHECK(expr)                                                  \
  do {                                                                  \
    if (!(expr)) {                                                      \
      std::fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__,     \
                   __LINE__, #expr);                                    \
      std::abort();                                                     \
    }                                                                   \
  } while (false)

namespace {

using SteadyClock = std::chrono::steady_clock;

std::atomic<int> g_sigalrm_count{0};

void SigAlrmHandler(int /*signum*/) noexcept {
  g_sigalrm_count.fetch_add(1, std::memory_order_relaxed);
}

struct ScopedSigAlrmTimer {
  struct sigaction old_sa{};
  struct itimerval old_it{};
  bool sa_installed = false;
  bool timer_installed = false;

  ScopedSigAlrmTimer(int interval_ms) {
    g_sigalrm_count.store(0, std::memory_order_relaxed);

    struct sigaction sa{};
    sa.sa_handler = &SigAlrmHandler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;  // Intentionally do NOT set SA_RESTART.
    TE_CHECK(::sigaction(SIGALRM, &sa, &old_sa) == 0);
    sa_installed = true;

    struct itimerval it{};
    it.it_value.tv_sec = 0;
    it.it_value.tv_usec = interval_ms * 1000;
    it.it_interval.tv_sec = 0;
    it.it_interval.tv_usec = interval_ms * 1000;
    TE_CHECK(::setitimer(ITIMER_REAL, &it, &old_it) == 0);
    timer_installed = true;
  }

  ~ScopedSigAlrmTimer() {
    if (timer_installed) {
      struct itimerval restore = old_it;
      TE_CHECK(::setitimer(ITIMER_REAL, &restore, nullptr) == 0);
    }
    if (sa_installed) {
      TE_CHECK(::sigaction(SIGALRM, &old_sa, nullptr) == 0);
    }
  }
};

void TestInvalidOptions() {
  using namespace te::io_uring;

  // 1) entries == 0.
  {
    RingOptions opts;
    opts.entries = 0;
    auto res = IoUring::Create(opts);
    TE_CHECK(!res.ok());
    TE_CHECK(res.status().code() == StatusCode::kInvalidArgument);
  }

  // 2) enable_sqpoll && enable_coop_taskrun.
  {
    RingOptions opts;
    opts.entries = 8;
    opts.enable_sqpoll = true;
    opts.enable_coop_taskrun = true;
    auto res = IoUring::Create(opts);
    TE_CHECK(!res.ok());
    TE_CHECK(res.status().code() == StatusCode::kInvalidArgument);
  }

  // 3) sq_thread_cpu >= 0 && !enable_sqpoll.
  {
    RingOptions opts;
    opts.entries = 8;
    opts.enable_sqpoll = false;
    opts.sq_thread_cpu = 0;
    auto res = IoUring::Create(opts);
    TE_CHECK(!res.ok());
    TE_CHECK(res.status().code() == StatusCode::kInvalidArgument);
  }

  // 4) sq_thread_cpu > 0 && !enable_sqpoll.
  {
    RingOptions opts;
    opts.entries = 8;
    opts.enable_sqpoll = false;
    opts.sq_thread_cpu = 2;
    auto res = IoUring::Create(opts);
    TE_CHECK(!res.ok());
    TE_CHECK(res.status().code() == StatusCode::kInvalidArgument);
  }
}

void TestCapabilitiesAndCreateVariants() {
  using namespace te::io_uring;

  // Standard creation with default options.
  {
    RingOptions opts;
    opts.entries = 32;
    auto res = IoUring::Create(opts);
    TE_CHECK(res.ok());
    auto& ring = **res;

    TE_CHECK(ring.ring_fd() >= 0);
    TE_CHECK(ring.sq_entries() == 32U);
    TE_CHECK(ring.cq_entries() == 64U);
    TE_CHECK(ring.sq_dropped() == 0U);
    TE_CHECK(ring.cq_overflow() == 0U);

    // Linux 6.8 opcode sanity checks.
    TE_CHECK(ring.SupportsOpcode(Opcode::kNop));
    TE_CHECK(ring.SupportsOpcode(Opcode::kRead));
    TE_CHECK(ring.SupportsOpcode(Opcode::kWrite));
    TE_CHECK(ring.SupportsOpcode(Opcode::kPollAdd));
    TE_CHECK(ring.SupportsOpcode(Opcode::kAccept));
    TE_CHECK(!ring.SupportsOpcode(Opcode::kCount));

    // Feature checks.
    TE_CHECK(!ring.SupportsFeature(0U));
    TE_CHECK(ring.SupportsFeature(RingFeature::kSingleMmap) ==
             ring.is_single_mmap());
    TE_CHECK(ring.SupportsFeature(RingFeature::kNoDrop) == ring.has_nodrop());
    TE_CHECK(ring.SupportsFeature(RingFeature::kExtArg) == ring.has_ext_arg());
    TE_CHECK(ring.SupportsFeature(ToRingFeatureBits(RingFeature::kSingleMmap)));
    TE_CHECK(ring.is_single_mmap());
    TE_CHECK(ring.has_nodrop());
    TE_CHECK(ring.has_ext_arg());
  }

  // Non-power-of-2 entries (13) and explicit cq_entries.
  {
    RingOptions opts;
    opts.entries = 13;
    opts.cq_entries = 40;
    auto res = IoUring::Create(opts);
    TE_CHECK(res.ok());
    auto& ring = **res;

    TE_CHECK(ring.sq_entries() >= 13U);
    TE_CHECK(ring.cq_entries() >= 40U);

    Sqe* sqe = ring.GetSqe();
    TE_CHECK(sqe != nullptr);
    PrepNop(sqe, 0x1313ULL);
    auto sub = ring.SubmitAndWait(1, std::chrono::milliseconds(500));
    TE_CHECK(sub.ok());
    TE_CHECK(*sub == 1);

    CqeView cqe;
    TE_CHECK(ring.PeekBatchCqe(&cqe, 1) == 1);
    TE_CHECK(cqe.res() == 0);
    TE_CHECK(cqe.user_data() == 0x1313ULL);
    ring.CqAdvance(1);
  }

  // Single-issuer + coop_taskrun (no sqpoll).
  {
    RingOptions opts;
    opts.entries = 16;
    opts.enable_single_issuer = true;
    opts.enable_coop_taskrun = true;
    auto res = IoUring::Create(opts);
    TE_CHECK(res.ok());
    auto& ring = **res;

    Sqe* sqe = ring.GetSqe();
    TE_CHECK(sqe != nullptr);
    PrepNop(sqe, 0x2020ULL);
    auto sub = ring.SubmitAndWait(1, std::chrono::milliseconds(500));
    TE_CHECK(sub.ok());
    CqeView cqe;
    TE_CHECK(ring.PeekBatchCqe(&cqe, 1) == 1);
    TE_CHECK(cqe.res() == 0);
    TE_CHECK(cqe.user_data() == 0x2020ULL);
    ring.CqAdvance(1);
  }
}

void TestTenThousandNops() {
  using namespace te::io_uring;

  // Use a small ring (sq=16, cq=32) so batches exceed both SQ and CQ capacity
  // and exercise wrap-around, CQ overflow flushing, and strict cursor advance.
  RingOptions opts;
  opts.entries = 16;
  opts.cq_entries = 32;
  auto res = IoUring::Create(opts);
  TE_CHECK(res.ok());
  auto& ring = **res;

  constexpr std::size_t kTotalNops = 10000;
  constexpr std::uint64_t kBaseUserData = 0xAA00000000ULL;
  std::vector<bool> seen(kTotalNops, false);

  std::size_t submitted = 0;
  std::size_t reaped = 0;
  CqeView batch[24];

  while (reaped < kTotalNops) {
    // Submit bursts that intentionally exceed CQ capacity occasionally.
    const std::size_t wave_target =
        std::min<std::size_t>(ring.sq_entries() * 3, kTotalNops - submitted);
    std::size_t wave_submitted = 0;

    while (wave_submitted < wave_target) {
      std::size_t in_sq = 0;
      while (in_sq < ring.sq_entries() && wave_submitted + in_sq < wave_target) {
        Sqe* sqe = ring.GetSqe();
        if (sqe == nullptr) {
          break;
        }
        PrepNop(sqe, kBaseUserData + submitted + wave_submitted + in_sq);
        ++in_sq;
      }
      TE_CHECK(in_sq > 0);
      auto sub = ring.Submit();
      TE_CHECK(sub.ok());
      TE_CHECK(*sub == static_cast<int>(in_sq));
      wave_submitted += in_sq;
    }
    submitted += wave_submitted;

    // Drain ready CQEs (including overflow entries).
    while (reaped < submitted) {
      Status flush_st = ring.FlushCqOverflow();
      TE_CHECK(flush_st.ok());
      const std::size_t n = ring.PeekBatchCqe(batch, std::size(batch));
      if (n == 0) {
        auto wait_res = ring.SubmitAndWait(1, std::chrono::milliseconds(500));
        TE_CHECK(wait_res.ok());
        continue;
      }
      for (std::size_t i = 0; i < n; ++i) {
        TE_CHECK(batch[i].res() == 0);
        TE_CHECK(batch[i].flags() == 0);
        TE_CHECK(batch[i].user_data() >= kBaseUserData);
        const std::size_t idx =
            static_cast<std::size_t>(batch[i].user_data() - kBaseUserData);
        TE_CHECK(idx < kTotalNops);
        TE_CHECK(!seen[idx]);
        seen[idx] = true;
      }
      ring.CqAdvance(n);
      reaped += n;
    }
  }

  TE_CHECK(submitted == kTotalNops);
  TE_CHECK(reaped == kTotalNops);
  TE_CHECK(ring.sq_dropped() == 0U);
  TE_CHECK(ring.PeekBatchCqe(batch, std::size(batch)) == 0);
  for (std::size_t i = 0; i < kTotalNops; ++i) {
    TE_CHECK(seen[i]);
  }
}

void TestSqFullAndRecovery() {
  using namespace te::io_uring;

  RingOptions opts;
  opts.entries = 8;
  auto res = IoUring::Create(opts);
  TE_CHECK(res.ok());
  auto& ring = **res;
  TE_CHECK(ring.has_ext_arg());

  const std::uint32_t cap = ring.sq_entries();
  for (std::uint32_t i = 0; i < cap; ++i) {
    Sqe* sqe = ring.GetSqe();
    TE_CHECK(sqe != nullptr);
    PrepNop(sqe, 100 + i);
  }

  // (sq_entries + 1)-th GetSqe() must return nullptr.
  TE_CHECK(ring.GetSqe() == nullptr);

  // Submit flushes all pending SQEs and frees all slots immediately.
  auto sub = ring.Submit();
  TE_CHECK(sub.ok());
  TE_CHECK(*sub == static_cast<int>(cap));

  // Verify immediate recovery.
  Sqe* recovered = ring.GetSqe();
  TE_CHECK(recovered != nullptr);
  PrepNop(recovered, 999);
  auto sub2 = ring.SubmitAndWait(cap + 1, std::chrono::milliseconds(500));
  TE_CHECK(sub2.ok());
  TE_CHECK(*sub2 == 1);

  std::size_t reaped = 0;
  CqeView buf[16];
  while (reaped < cap + 1) {
    const std::size_t n = ring.PeekBatchCqe(buf, std::size(buf));
    TE_CHECK(n > 0);
    for (std::size_t i = 0; i < n; ++i) {
      TE_CHECK(buf[i].res() == 0);
    }
    ring.CqAdvance(n);
    reaped += n;
  }
  TE_CHECK(reaped == cap + 1);
}

void TestSubmitAndWaitBehavior(bool use_ext_arg) {
  using namespace te::io_uring;
  using te::io_uring::detail::IoUringTestAccess;

  RingOptions opts;
  opts.entries = 16;
  auto res = IoUring::Create(opts);
  TE_CHECK(res.ok());
  auto& ring = **res;
  IoUringTestAccess::SetUseExtArg(ring, use_ext_arg);

  // 1) timeout == 0 returns immediately (non-blocking) with no completions.
  {
    const auto t0 = SteadyClock::now();
    auto r = ring.SubmitAndWait(1, std::chrono::nanoseconds{0});
    const auto elapsed =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            SteadyClock::now() - t0);
    TE_CHECK(r.ok());
    TE_CHECK(*r == 0);
    TE_CHECK(elapsed.count() < 100);
  }

  // 2) wait_nr == 0 with pending NOPs submits them and returns immediately.
  {
    for (int i = 0; i < 3; ++i) {
      Sqe* sqe = ring.GetSqe();
      TE_CHECK(sqe != nullptr);
      PrepNop(sqe, 500 + static_cast<std::uint64_t>(i));
    }
    auto r = ring.SubmitAndWait(0, std::chrono::milliseconds(50));
    TE_CHECK(r.ok());
    TE_CHECK(*r == 3);

    // Wait for those 3 NOPs to complete (covers user-completes-first path
    // in fallback mode as well).
    auto w = ring.SubmitAndWait(3, std::chrono::milliseconds(500));
    TE_CHECK(w.ok());
    TE_CHECK(*w == 0);

    CqeView out[4];
    std::size_t got = 0;
    while (got < 3) {
      const std::size_t n = ring.PeekBatchCqe(out, std::size(out));
      TE_CHECK(n > 0);
      for (std::size_t i = 0; i < n; ++i) {
        TE_CHECK(out[i].res() == 0);
        TE_CHECK(out[i].user_data() >= 500 && out[i].user_data() < 503);
      }
      ring.CqAdvance(n);
      got += n;
    }
    TE_CHECK(IoUringTestAccess::StashedCqeCount(ring) == 0);
  }

  // 3) Positive timeout (25ms) with wait_nr == 1 and 0 submitted requests.
  {
    const auto t0 = SteadyClock::now();
    auto r = ring.SubmitAndWait(1, std::chrono::milliseconds(25));
    const auto elapsed =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            SteadyClock::now() - t0);
    TE_CHECK(!r.ok());
    TE_CHECK(r.status().code() == StatusCode::kTimedOut);
    TE_CHECK(elapsed.count() >= 15);
    TE_CHECK(elapsed.count() < 500);
    TE_CHECK(IoUringTestAccess::StashedCqeCount(ring) == 0);
    CqeView out[4];
    TE_CHECK(ring.PeekBatchCqe(out, std::size(out)) == 0);
  }

  // 4) EINTR budget preservation: SIGALRM every 15ms during a 60ms wait.
  {
    ScopedSigAlrmTimer timer(15);
    const auto t0 = SteadyClock::now();
    auto r = ring.SubmitAndWait(1, std::chrono::milliseconds(60));
    const auto elapsed =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            SteadyClock::now() - t0);
    const int alarms = g_sigalrm_count.load(std::memory_order_relaxed);
    std::printf("EINTR test (ext_arg=%d): elapsed=%lldms alarms=%d\n",
                use_ext_arg ? 1 : 0, static_cast<long long>(elapsed.count()),
                alarms);
    TE_CHECK(!r.ok());
    TE_CHECK(r.status().code() == StatusCode::kTimedOut);
    TE_CHECK(alarms >= 2);
    TE_CHECK(elapsed.count() >= 45);
    TE_CHECK(elapsed.count() < 500);
    TE_CHECK(IoUringTestAccess::StashedCqeCount(ring) == 0);
    CqeView out[4];
    TE_CHECK(ring.PeekBatchCqe(out, std::size(out)) == 0);
  }

  // 5) Fallback path: submit user NOP alongside wait_nr == 1 with long timeout
  //    so user request completes first and sentinel must be cancelled/swallowed.
  {
    Sqe* sqe = ring.GetSqe();
    TE_CHECK(sqe != nullptr);
    PrepNop(sqe, 0xCAFE1234ULL);
    auto r = ring.SubmitAndWait(1, std::chrono::milliseconds(2000));
    TE_CHECK(r.ok());
    TE_CHECK(*r == 1);

    CqeView out[4];
    TE_CHECK(ring.PeekBatchCqe(out, std::size(out)) == 1);
    TE_CHECK(out[0].res() == 0);
    TE_CHECK(out[0].user_data() == 0xCAFE1234ULL);
    ring.CqAdvance(1);
    TE_CHECK(ring.PeekBatchCqe(out, std::size(out)) == 0);
    TE_CHECK(IoUringTestAccess::StashedCqeCount(ring) == 0);
  }

  // 6) Infinite wait with pending NOP.
  {
    Sqe* sqe = ring.GetSqe();
    TE_CHECK(sqe != nullptr);
    PrepNop(sqe, 0xDEADBEEFULL);
    auto r = ring.SubmitAndWait(1);
    TE_CHECK(r.ok());
    TE_CHECK(*r == 1);

    CqeView out[2];
    TE_CHECK(ring.PeekBatchCqe(out, std::size(out)) == 1);
    TE_CHECK(out[0].res() == 0);
    TE_CHECK(out[0].user_data() == 0xDEADBEEFULL);
    ring.CqAdvance(1);
  }
}

void TestStashedCqesAndStraddlingAdvance() {
  using namespace te::io_uring;
  using te::io_uring::detail::IoUringTestAccess;

  RingOptions opts;
  opts.entries = 16;
  auto res = IoUring::Create(opts);
  TE_CHECK(res.ok());
  auto& ring = **res;

  // Verify sentinel constants are exposed publicly and distinct.
  static_assert(kTimeoutSentinelUserData != kCancelSentinelUserData);
  static_assert(kTimeoutSentinelUserData != 0);
  static_assert(kCancelSentinelUserData != 0);

  // 1) Non-empty stashed_cqes + SubmitAndWait(wait_nr) must NOT deadlock
  //    in infinite wait mode (kernel_wait_nr = wait_nr - stashed).
  {
    IoUringTestAccess::PushStashedCqe(ring, CqeView(0x1001ULL, 11, 0));
    IoUringTestAccess::PushStashedCqe(ring, CqeView(0x1002ULL, 22, 0));
    TE_CHECK(IoUringTestAccess::StashedCqeCount(ring) == 2);

    // Already satisfied by stashed_cqes alone -> returns immediately.
    auto r0 = ring.SubmitAndWait(2);
    TE_CHECK(r0.ok());
    TE_CHECK(*r0 == 0);

    // Submit 1 real NOP and wait for total 3 (2 stashed + 1 kernel).
    Sqe* sqe = ring.GetSqe();
    TE_CHECK(sqe != nullptr);
    PrepNop(sqe, 0x2001ULL);
    auto r1 = ring.SubmitAndWait(3);
    TE_CHECK(r1.ok());
    TE_CHECK(*r1 == 1);

    // Drain all 3 in order.
    CqeView out[4];
    TE_CHECK(ring.PeekBatchCqe(out, std::size(out)) == 3);
    TE_CHECK(out[0].user_data() == 0x1001ULL && out[0].res() == 11);
    TE_CHECK(out[1].user_data() == 0x1002ULL && out[1].res() == 22);
    TE_CHECK(out[2].user_data() == 0x2001ULL && out[2].res() == 0);
    ring.CqAdvance(3);
    TE_CHECK(IoUringTestAccess::StashedCqeCount(ring) == 0);
    TE_CHECK(ring.PeekBatchCqe(out, std::size(out)) == 0);
  }

  // 2) Non-empty stashed_cqes + SubmitAndWait(wait_nr, timeout) in EXT_ARG
  //    mode must subtract stashed count and NOT time out or deadlock.
  {
    IoUringTestAccess::PushStashedCqe(ring, CqeView(0x3001ULL, 33, 0));
    IoUringTestAccess::PushStashedCqe(ring, CqeView(0x3002ULL, 44, 0));

    Sqe* sqe = ring.GetSqe();
    TE_CHECK(sqe != nullptr);
    PrepNop(sqe, 0x4001ULL);
    auto r = ring.SubmitAndWait(3, std::chrono::milliseconds(500));
    TE_CHECK(r.ok());
    TE_CHECK(*r == 1);

    // Add 2 more real NOPs so CQ ring has 3 entries alongside 2 stashed (5).
    for (int i = 0; i < 2; ++i) {
      Sqe* s = ring.GetSqe();
      TE_CHECK(s != nullptr);
      PrepNop(s, 0x4002ULL + static_cast<std::uint64_t>(i));
    }
    auto w = ring.SubmitAndWait(5, std::chrono::milliseconds(500));
    TE_CHECK(w.ok());
    TE_CHECK(*w == 2);

    // PeekBatchCqe / CqAdvance straddling stashed_cqes and real CQ ring.
    CqeView out[4];
    TE_CHECK(ring.PeekBatchCqe(out, 4) == 4);
    TE_CHECK(out[0].user_data() == 0x3001ULL);
    TE_CHECK(out[1].user_data() == 0x3002ULL);
    TE_CHECK(out[2].user_data() == 0x4001ULL);
    TE_CHECK(out[3].user_data() == 0x4002ULL);

    // Advance 1 (strictly inside stash: 1 stashed + 3 kernel left).
    ring.CqAdvance(1);
    TE_CHECK(IoUringTestAccess::StashedCqeCount(ring) == 1);
    TE_CHECK(ring.PeekBatchCqe(out, 4) == 4);
    TE_CHECK(out[0].user_data() == 0x3002ULL);
    TE_CHECK(out[1].user_data() == 0x4001ULL);
    TE_CHECK(out[2].user_data() == 0x4002ULL);
    TE_CHECK(out[3].user_data() == 0x4003ULL);

    // Advance 2 (straddles boundary: consumes last 1 stash + 1 kernel).
    ring.CqAdvance(2);
    TE_CHECK(IoUringTestAccess::StashedCqeCount(ring) == 0);
    TE_CHECK(ring.PeekBatchCqe(out, 4) == 2);
    TE_CHECK(out[0].user_data() == 0x4002ULL);
    TE_CHECK(out[1].user_data() == 0x4003ULL);

    ring.CqAdvance(2);
    TE_CHECK(ring.PeekBatchCqe(out, 4) == 0);
  }
}

void TestSqPollWithoutPrivilegeOrSuccess() {
  using namespace te::io_uring;

  RingOptions opts;
  opts.entries = 8;
  opts.enable_sqpoll = true;
  opts.sq_thread_idle_ms = 20;
  opts.sq_thread_cpu = 0;
  auto res = IoUring::Create(opts);
  if (res.ok()) {
    auto& ring = **res;
    Sqe* sqe = ring.GetSqe();
    TE_CHECK(sqe != nullptr);
    PrepNop(sqe, 0x7777ULL);
    auto w = ring.SubmitAndWait(1, std::chrono::milliseconds(500));
    TE_CHECK(w.ok());
    CqeView cqe;
    TE_CHECK(ring.PeekBatchCqe(&cqe, 1) == 1);
    TE_CHECK(cqe.res() == 0);
    TE_CHECK(cqe.user_data() == 0x7777ULL);
    ring.CqAdvance(1);
    std::printf("SQPOLL+SQ_AFF test: succeeded (privileged host)\n");
  } else {
    TE_CHECK(res.status().code() == StatusCode::kPermissionDenied ||
             res.status().code() == StatusCode::kInvalidArgument ||
             res.status().code() == StatusCode::kNotSupported);
    std::printf("SQPOLL+SQ_AFF test: clean error (%s)\n",
                res.status().ToString().c_str());
  }
}

}  // namespace

int main() {
  TestInvalidOptions();
  TestCapabilitiesAndCreateVariants();
  TestTenThousandNops();
  TestSqFullAndRecovery();
  TestSubmitAndWaitBehavior(/*use_ext_arg=*/true);
  TestSubmitAndWaitBehavior(/*use_ext_arg=*/false);
  TestStashedCqesAndStraddlingAdvance();
  TestSqPollWithoutPrivilegeOrSuccess();
  std::printf("te_io_uring_io_ring_test PASSED\n");
  return 0;
}