#include "te/io_uring/cqe.h"

// Verify public header does not leak <linux/io_uring.h> or IORING_* macros.
#if defined(LINUX_IO_URING_H) || defined(IORING_CQE_F_BUFFER) ||       \
    defined(IORING_CQE_F_MORE) || defined(IORING_CQE_F_SOCK_NONEMPTY) || \
    defined(IORING_CQE_F_NOTIF) || defined(IORING_SQ_CQ_OVERFLOW) ||   \
    defined(IORING_ENTER_GETEVENTS)
#error "Public te/io_uring/cqe.h must not leak <linux/io_uring.h> macros"
#endif

#include <linux/io_uring.h>
#include <sys/mman.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <limits>
#include <type_traits>
#include <vector>

#include "cqe_ops.h"
#include "ring_memory.h"
#include "sys_uring.h"
#include "te/io_uring/sqe.h"

#define TE_CHECK(expr)                                                     \
  do {                                                                     \
    if (!(expr)) {                                                         \
      std::fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__,        \
                   __LINE__, #expr);                                       \
      std::abort();                                                        \
    }                                                                      \
  } while (false)

namespace {

struct SyntheticRing {
  struct io_uring_params params{};
  void* mem = nullptr;
  std::size_t mem_len = 0;
  te::io_uring::detail::RingMemory ring;

  std::uint32_t* sq_flags_ptr() const noexcept {
    return reinterpret_cast<std::uint32_t*>(
        static_cast<std::uint8_t*>(mem) + params.sq_off.flags);
  }
  std::uint32_t* cq_head_ptr() const noexcept {
    return reinterpret_cast<std::uint32_t*>(
        static_cast<std::uint8_t*>(mem) + params.cq_off.head);
  }
  std::uint32_t* cq_tail_ptr() const noexcept {
    return reinterpret_cast<std::uint32_t*>(
        static_cast<std::uint8_t*>(mem) + params.cq_off.tail);
  }
  struct io_uring_cqe* cqes_ptr() const noexcept {
    return reinterpret_cast<struct io_uring_cqe*>(
        static_cast<std::uint8_t*>(mem) + params.cq_off.cqes);
  }

  void SetSqFlags(std::uint32_t v) const noexcept {
    __atomic_store_n(sq_flags_ptr(), v, __ATOMIC_RELAXED);
  }
  void SetCqHead(std::uint32_t v) const noexcept {
    __atomic_store_n(cq_head_ptr(), v, __ATOMIC_RELAXED);
  }
  void SetCqTail(std::uint32_t v) const noexcept {
    __atomic_store_n(cq_tail_ptr(), v, __ATOMIC_RELEASE);
  }
  void WriteCqe(std::uint32_t slot, std::uint64_t user_data, std::int32_t res,
                std::uint32_t flags) const noexcept {
    struct io_uring_cqe cqe{};
    cqe.user_data = user_data;
    cqe.res = res;
    cqe.flags = flags;
    std::memcpy(&cqes_ptr()[slot], &cqe, sizeof(cqe));
  }
};

SyntheticRing* g_syn = nullptr;

void* SynMmap(void* /*addr*/, std::size_t length, int /*prot*/, int /*flags*/,
              int /*fd*/, off_t offset) {
  TE_CHECK(g_syn != nullptr);
  if (offset == static_cast<off_t>(IORING_OFF_SQ_RING)) {
    void* p = ::mmap(nullptr, length, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    TE_CHECK(p != MAP_FAILED);
    g_syn->mem = p;
    g_syn->mem_len = length;
    auto* b = static_cast<std::uint8_t*>(p);
    auto write_u32 = [b](std::size_t off, std::uint32_t v) {
      std::memcpy(b + off, &v, sizeof(v));
    };
    write_u32(g_syn->params.sq_off.ring_entries, g_syn->params.sq_entries);
    write_u32(g_syn->params.sq_off.ring_mask, g_syn->params.sq_entries - 1);
    write_u32(g_syn->params.cq_off.ring_entries, g_syn->params.cq_entries);
    write_u32(g_syn->params.cq_off.ring_mask, g_syn->params.cq_entries - 1);
    return p;
  }
  TE_CHECK(offset == static_cast<off_t>(IORING_OFF_SQES));
  return ::mmap(nullptr, length, PROT_READ | PROT_WRITE,
                MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
}

int SynMunmap(void* addr, std::size_t length) {
  return ::munmap(addr, length);
}

int SynClose(int /*fd*/) {
  TE_CHECK(false && "owns_fd=false must not close fd");
  return 0;
}

SyntheticRing MakeSyntheticRing(std::uint32_t sq_entries,
                                std::uint32_t cq_entries, int fd = 42) {
  SyntheticRing syn;
  syn.params.sq_entries = sq_entries;
  syn.params.cq_entries = cq_entries;
  syn.params.features = IORING_FEAT_SINGLE_MMAP | IORING_FEAT_NODROP;

  syn.params.sq_off.head = 0;
  syn.params.sq_off.tail = 4;
  syn.params.sq_off.ring_mask = 8;
  syn.params.sq_off.ring_entries = 12;
  syn.params.sq_off.flags = 16;
  syn.params.sq_off.dropped = 20;
  syn.params.sq_off.array = 64;

  syn.params.cq_off.head = 24;
  syn.params.cq_off.tail = 28;
  syn.params.cq_off.ring_mask = 32;
  syn.params.cq_off.ring_entries = 36;
  syn.params.cq_off.overflow = 40;
  syn.params.cq_off.cqes = 128;

  g_syn = &syn;
  te::io_uring::detail::RingMemoryHooks hooks{&SynMmap, &SynMunmap, &SynClose};
  auto res = te::io_uring::detail::RingMemory::MapWithHooks(
      fd, syn.params, /*owns_fd=*/false, hooks);
  g_syn = nullptr;
  TE_CHECK(res.ok());
  syn.ring = std::move(*res);
  return syn;
}

void TestCqeViewFlagsAndBufferId() {
  using namespace te::io_uring;

  static_assert(std::is_default_constructible_v<CqeView>);
  static_assert(std::is_trivially_copyable_v<CqeView>);
  static_assert(std::is_standard_layout_v<CqeView>);
  static_assert(sizeof(CqeView) == 16);

  static_assert(ToCqeFlagBits(CqeFlag::kBuffer) == IORING_CQE_F_BUFFER);
  static_assert(ToCqeFlagBits(CqeFlag::kMore) == IORING_CQE_F_MORE);
  static_assert(ToCqeFlagBits(CqeFlag::kSockNonempty) ==
                IORING_CQE_F_SOCK_NONEMPTY);
  static_assert(ToCqeFlagBits(CqeFlag::kNotif) == IORING_CQE_F_NOTIF);

  // Default-constructed value.
  constexpr CqeView def{};
  static_assert(def.user_data() == 0);
  static_assert(def.res() == 0);
  static_assert(def.flags() == 0);
  static_assert(!def.HasMore());
  static_assert(!def.HasBuffer());
  static_assert(!def.HasSockNonempty());
  static_assert(!def.IsNotif());
  static_assert(def.BufferId() == 0);

  // Negative result preservation.
  const CqeView err(0xCAFEBABE11223344ULL, -ECANCELED, 0U);
  TE_CHECK(err.user_data() == 0xCAFEBABE11223344ULL);
  TE_CHECK(err.res() == -ECANCELED);
  TE_CHECK(err.flags() == 0U);
  TE_CHECK(!err.HasMore());
  TE_CHECK(!err.HasBuffer());
  TE_CHECK(!err.HasSockNonempty());
  TE_CHECK(!err.IsNotif());
  TE_CHECK(err.BufferId() == 0U);

  // Flag bit combinations.
  CqeFlag combo = CqeFlag::kNone;
  TE_CHECK(!HasCqeFlag(combo, CqeFlag::kNone));
  combo |= CqeFlag::kMore;
  combo |= CqeFlag::kSockNonempty;
  TE_CHECK(HasCqeFlag(combo, CqeFlag::kMore | CqeFlag::kSockNonempty));
  TE_CHECK(!HasCqeFlag(combo, CqeFlag::kBuffer));
  TE_CHECK((combo & CqeFlag::kMore) == CqeFlag::kMore);
  TE_CHECK((combo ^ CqeFlag::kMore) == CqeFlag::kSockNonempty);
  combo &= ~CqeFlag::kMore;
  TE_CHECK(combo == CqeFlag::kSockNonempty);

  // BufferId extraction across edge values and combined flags.
  const std::uint16_t buf_ids[] = {0x0000U, 0x0001U, 0x1234U, 0xFFFFU};
  const std::uint32_t low_flags_cases[] = {
      0U,
      IORING_CQE_F_BUFFER,
      IORING_CQE_F_MORE,
      IORING_CQE_F_BUFFER | IORING_CQE_F_MORE,
      IORING_CQE_F_BUFFER | IORING_CQE_F_SOCK_NONEMPTY,
      IORING_CQE_F_BUFFER | IORING_CQE_F_MORE | IORING_CQE_F_SOCK_NONEMPTY |
          IORING_CQE_F_NOTIF,
  };

  for (const std::uint16_t bid : buf_ids) {
    for (const std::uint32_t low : low_flags_cases) {
      const std::uint32_t flags =
          low | (static_cast<std::uint32_t>(bid) << kCqeBufferShift);
      const CqeView cqe(static_cast<std::uint64_t>(bid), 128, flags);
      TE_CHECK(cqe.flags() == flags);
      TE_CHECK(cqe.HasBuffer() == ((low & IORING_CQE_F_BUFFER) != 0));
      TE_CHECK(cqe.HasMore() == ((low & IORING_CQE_F_MORE) != 0));
      TE_CHECK(cqe.HasSockNonempty() ==
               ((low & IORING_CQE_F_SOCK_NONEMPTY) != 0));
      TE_CHECK(cqe.IsNotif() == ((low & IORING_CQE_F_NOTIF) != 0));
      TE_CHECK(cqe.BufferId() == bid);
    }
  }
}

void TestPeekBatchEdgeCases() {
  using namespace te::io_uring;
  using namespace te::io_uring::detail;

  RingMemory invalid;
  CqeView buf[4];
  TE_CHECK(CqAvailable(invalid) == 0);
  TE_CHECK(PeekBatchCqe(invalid, buf, 4) == 0);
  TE_CHECK(PeekBatchCqe(invalid, nullptr, 4) == 0);
  TE_CHECK(PeekBatchCqe(invalid, buf, 0) == 0);

  SyntheticRing syn = MakeSyntheticRing(4, 8);
  syn.WriteCqe(0, 1001, 0, 0);
  syn.SetCqHead(0);
  syn.SetCqTail(1);

  TE_CHECK(CqAvailable(syn.ring) == 1);
  TE_CHECK(PeekBatchCqe(syn.ring, nullptr, 4) == 0);
  TE_CHECK(PeekBatchCqe(syn.ring, buf, 0) == 0);
  TE_CHECK(syn.ring.LoadCqHead() == 0);

  // CqAdvance(0) must be a no-op.
  CqAdvance(syn.ring, 0);
  TE_CHECK(syn.ring.LoadCqHead() == 0);

  // Actual peek does not advance head.
  TE_CHECK(PeekBatchCqe(syn.ring, buf, 4) == 1);
  TE_CHECK(buf[0].user_data() == 1001);
  TE_CHECK(syn.ring.LoadCqHead() == 0);

  CqAdvance(syn.ring, 1);
  TE_CHECK(syn.ring.LoadCqHead() == 1);
  TE_CHECK(CqAvailable(syn.ring) == 0);
  TE_CHECK(PeekBatchCqe(syn.ring, buf, 4) == 0);
}

void TestWrapAroundIndices() {
  using namespace te::io_uring;
  using namespace te::io_uring::detail;

  SyntheticRing syn = MakeSyntheticRing(4, 8);
  const std::uint32_t start_head = std::numeric_limits<std::uint32_t>::max() - 2;
  const std::uint32_t end_tail = 2;  // 5 entries across uint32_t wrap-around.
  TE_CHECK(static_cast<std::uint32_t>(end_tail - start_head) == 5U);

  for (std::uint32_t i = 0; i < 5; ++i) {
    const std::uint32_t idx =
        static_cast<std::uint32_t>(start_head + i) & syn.ring.cq_ring_mask();
    syn.WriteCqe(idx, 0xABCD0000ULL + i, static_cast<std::int32_t>(i * 10),
                 (i % 2 == 0) ? IORING_CQE_F_MORE : 0U);
  }
  syn.SetCqHead(start_head);
  syn.SetCqTail(end_tail);

  TE_CHECK(CqAvailable(syn.ring) == 5U);

  // First peek 3 (do not advance yet -> re-peek returns identical entries).
  CqeView out[8];
  TE_CHECK(PeekBatchCqe(syn.ring, out, 3) == 3U);
  TE_CHECK(syn.ring.LoadCqHead() == start_head);
  for (std::uint32_t i = 0; i < 3; ++i) {
    TE_CHECK(out[i].user_data() == 0xABCD0000ULL + i);
    TE_CHECK(out[i].res() == static_cast<std::int32_t>(i * 10));
    TE_CHECK(out[i].HasMore() == (i % 2 == 0));
  }

  CqAdvance(syn.ring, 3);
  TE_CHECK(syn.ring.LoadCqHead() == 0U);  // Wrapped cleanly to 0.
  TE_CHECK(CqAvailable(syn.ring) == 2U);

  // Second peek asks for more than available -> capped at 2.
  TE_CHECK(PeekBatchCqe(syn.ring, out, 8) == 2U);
  for (std::uint32_t i = 0; i < 2; ++i) {
    TE_CHECK(out[i].user_data() == 0xABCD0000ULL + 3 + i);
    TE_CHECK(out[i].res() == static_cast<std::int32_t>((3 + i) * 10));
    TE_CHECK(out[i].HasMore() == ((3 + i) % 2 == 0));
  }

  CqAdvance(syn.ring, 2);
  TE_CHECK(syn.ring.LoadCqHead() == end_tail);
  TE_CHECK(CqAvailable(syn.ring) == 0U);
  TE_CHECK(PeekBatchCqe(syn.ring, out, 8) == 0U);
}

struct MockEnterState {
  int calls = 0;
  int expected_fd = -1;
  SyntheticRing* syn = nullptr;
  std::vector<int> returns;
  std::vector<std::uint32_t> flags_after;
  std::vector<std::uint32_t> tail_after;
};

MockEnterState* g_enter = nullptr;

int MockEnter(int fd, std::uint32_t to_submit, std::uint32_t min_complete,
              std::uint32_t flags, const void* arg, std::size_t arg_sz) {
  TE_CHECK(g_enter != nullptr);
  TE_CHECK(fd == g_enter->expected_fd);
  TE_CHECK(to_submit == 0);
  TE_CHECK(min_complete == 0);
  TE_CHECK(flags == IORING_ENTER_GETEVENTS);
  TE_CHECK(arg == nullptr);
  TE_CHECK(arg_sz == 0);

  const std::size_t idx = static_cast<std::size_t>(g_enter->calls);
  ++g_enter->calls;
  TE_CHECK(idx < g_enter->returns.size());
  if (idx < g_enter->flags_after.size()) {
    g_enter->syn->SetSqFlags(g_enter->flags_after[idx]);
  }
  if (idx < g_enter->tail_after.size()) {
    g_enter->syn->SetCqTail(g_enter->tail_after[idx]);
  }
  return g_enter->returns[idx];
}

void TestFlushCqOverflowWithFn() {
  using namespace te::io_uring;
  using namespace te::io_uring::detail;

  // Invalid inputs.
  {
    RingMemory invalid;
    auto st = FlushCqOverflowWithFn(invalid, &MockEnter);
    TE_CHECK(!st.ok());
    TE_CHECK(st.code() == StatusCode::kInvalidArgument);

    SyntheticRing syn = MakeSyntheticRing(4, 8, 55);
    auto st2 = FlushCqOverflowWithFn(syn.ring, nullptr);
    TE_CHECK(!st2.ok());
    TE_CHECK(st2.code() == StatusCode::kInvalidArgument);
  }

  // 1) Flag clear -> 0 syscalls, Status::Ok().
  {
    SyntheticRing syn = MakeSyntheticRing(4, 8, 55);
    syn.SetSqFlags(0U);
    MockEnterState state;
    state.expected_fd = 55;
    state.syn = &syn;
    g_enter = &state;

    Status st = FlushCqOverflowWithFn(syn.ring, &MockEnter);
    TE_CHECK(st.ok());
    TE_CHECK(state.calls == 0);
    g_enter = nullptr;
  }

  // 2) Flag set, CQ completely full -> 0 syscalls (avoid spinning).
  {
    SyntheticRing syn = MakeSyntheticRing(4, 8, 55);
    syn.SetSqFlags(IORING_SQ_CQ_OVERFLOW);
    syn.SetCqHead(10);
    syn.SetCqTail(18);  // 8 == cq_entries
    MockEnterState state;
    state.expected_fd = 55;
    state.syn = &syn;
    g_enter = &state;

    Status st = FlushCqOverflowWithFn(syn.ring, &MockEnter);
    TE_CHECK(st.ok());
    TE_CHECK(state.calls == 0);
    g_enter = nullptr;
  }

  // 3) Retries -EINTR twice, succeeds on 3rd call and clears overflow.
  {
    SyntheticRing syn = MakeSyntheticRing(4, 8, 55);
    syn.SetSqFlags(IORING_SQ_CQ_OVERFLOW);
    syn.SetCqHead(0);
    syn.SetCqTail(2);
    MockEnterState state;
    state.expected_fd = 55;
    state.syn = &syn;
    state.returns = {-EINTR, -EINTR, 0};
    state.flags_after = {IORING_SQ_CQ_OVERFLOW, IORING_SQ_CQ_OVERFLOW, 0U};
    state.tail_after = {2, 2, 5};
    g_enter = &state;

    Status st = FlushCqOverflowWithFn(syn.ring, &MockEnter);
    TE_CHECK(st.ok());
    TE_CHECK(state.calls == 3);
    TE_CHECK((syn.ring.LoadSqFlags() & IORING_SQ_CQ_OVERFLOW) == 0);
    TE_CHECK(CqAvailable(syn.ring) == 5);
    g_enter = nullptr;
  }

  // 4) Non-EINTR errors propagate cleanly.
  {
    SyntheticRing syn = MakeSyntheticRing(4, 8, 55);
    syn.SetSqFlags(IORING_SQ_CQ_OVERFLOW);
    syn.SetCqHead(0);
    syn.SetCqTail(0);

    MockEnterState state;
    state.expected_fd = 55;
    state.syn = &syn;
    state.returns = {-EINVAL};
    g_enter = &state;

    Status st = FlushCqOverflowWithFn(syn.ring, &MockEnter);
    TE_CHECK(!st.ok());
    TE_CHECK(st.code() == StatusCode::kInvalidArgument);
    TE_CHECK(st.sys_errno() == EINVAL);
    TE_CHECK(state.calls == 1);

    state.calls = 0;
    state.returns = {-EPERM};
    Status st2 = FlushCqOverflowWithFn(syn.ring, &MockEnter);
    TE_CHECK(!st2.ok());
    TE_CHECK(st2.code() == StatusCode::kPermissionDenied);
    TE_CHECK(st2.sys_errno() == EPERM);
    TE_CHECK(state.calls == 1);
    g_enter = nullptr;
  }

  // 5) Making partial progress continues until CQ fills up, then returns Ok.
  {
    SyntheticRing syn = MakeSyntheticRing(4, 8, 55);
    syn.SetSqFlags(IORING_SQ_CQ_OVERFLOW);
    syn.SetCqHead(0);
    syn.SetCqTail(4);
    MockEnterState state;
    state.expected_fd = 55;
    state.syn = &syn;
    state.returns = {0, 0};
    state.flags_after = {IORING_SQ_CQ_OVERFLOW, IORING_SQ_CQ_OVERFLOW};
    state.tail_after = {6, 8};  // Full at 8 == cq_entries.
    g_enter = &state;

    Status st = FlushCqOverflowWithFn(syn.ring, &MockEnter);
    TE_CHECK(st.ok());
    TE_CHECK(state.calls == 2);
    TE_CHECK(CqAvailable(syn.ring) == 8);
    g_enter = nullptr;
  }

  // 6) No-progress success terminates instead of spinning indefinitely.
  {
    SyntheticRing syn = MakeSyntheticRing(4, 8, 55);
    syn.SetSqFlags(IORING_SQ_CQ_OVERFLOW);
    syn.SetCqHead(0);
    syn.SetCqTail(1);
    MockEnterState state;
    state.expected_fd = 55;
    state.syn = &syn;
    state.returns = {0};
    state.flags_after = {IORING_SQ_CQ_OVERFLOW};
    state.tail_after = {1};
    g_enter = &state;

    Status st = FlushCqOverflowWithFn(syn.ring, &MockEnter);
    TE_CHECK(st.ok());
    TE_CHECK(state.calls == 1);
    g_enter = nullptr;
  }
}

void TestRealIoUringOverflowBatchReap() {
  using namespace te::io_uring;
  using namespace te::io_uring::detail;

  struct io_uring_params params{};
  const int fd = IoUringSetup(8, &params);
  TE_CHECK(fd >= 0);

  auto ring_or = RingMemory::Map(fd, params, /*owns_fd=*/true);
  TE_CHECK(ring_or.ok());
  RingMemory ring = std::move(*ring_or);

  TE_CHECK(ring.sq_entries() == 8U);
  TE_CHECK(ring.cq_entries() == 16U);

  constexpr std::size_t kTotalOps = 40;  // > cq_entries (16)
  constexpr std::uint64_t kUserDataBase = 0x55000000ULL;

  // Submit all 40 NOPs in waves of sq_entries WITHOUT draining CQ in between
  // so CQ fills up and excess completions spill into the kernel overflow list.
  std::size_t submitted = 0;
  while (submitted < kTotalOps) {
    const std::size_t wave =
        std::min<std::size_t>(ring.sq_entries(), kTotalOps - submitted);
    std::uint32_t tail = ring.LoadSqTail();
    for (std::size_t i = 0; i < wave; ++i) {
      const std::uint32_t slot = tail & ring.sq_ring_mask();
      Sqe local_sqe;
      PrepNop(&local_sqe, kUserDataBase + submitted + i);
      std::memcpy(&ring.sqes()[slot], &local_sqe, sizeof(local_sqe));
      ring.StoreSqArrayEntry(slot, slot);
      ++tail;
    }
    ring.StoreSqTail(tail);

    int ret = -EINTR;
    while (ret == -EINTR) {
      ret = IoUringEnter(ring.ring_fd(), static_cast<std::uint32_t>(wave), 0, 0,
                         nullptr, 0);
    }
    TE_CHECK(ret == static_cast<int>(wave));
    submitted += wave;
  }

  const std::uint32_t initial_overflow = ring.LoadCqOverflow();
  const bool saw_overflow_flag =
      (ring.LoadSqFlags() & IORING_SQ_CQ_OVERFLOW) != 0;

  // Drain all 40 completions in partial chunks of 6 to exercise repeated
  // PeekBatchCqe, CqAdvance cursor updates, and FlushCqOverflow.
  std::array<bool, kTotalOps> seen{};
  std::size_t reaped = 0;
  CqeView batch[6];

  while (reaped < kTotalOps) {
    Status flush_st = FlushCqOverflow(ring);
    TE_CHECK(flush_st.ok());

    const std::uint32_t head_before = ring.LoadCqHead();
    const std::size_t n = PeekBatchCqe(ring, batch, std::size(batch));
    // PeekBatchCqe must never mutate cq.head.
    TE_CHECK(ring.LoadCqHead() == head_before);

    if (n == 0) {
      const int wait_ret = IoUringEnter(ring.ring_fd(), 0, 1,
                                        IORING_ENTER_GETEVENTS, nullptr, 0);
      TE_CHECK(wait_ret >= 0 || wait_ret == -EINTR);
      continue;
    }

    for (std::size_t i = 0; i < n; ++i) {
      TE_CHECK(batch[i].res() == 0);
      TE_CHECK(batch[i].flags() == 0);
      TE_CHECK(batch[i].user_data() >= kUserDataBase);
      const std::size_t idx =
          static_cast<std::size_t>(batch[i].user_data() - kUserDataBase);
      TE_CHECK(idx < kTotalOps);
      TE_CHECK(!seen[idx]);
      seen[idx] = true;
    }

    CqAdvance(ring, n);
    TE_CHECK(ring.LoadCqHead() ==
             static_cast<std::uint32_t>(head_before + n));
    reaped += n;
  }

  TE_CHECK(reaped == kTotalOps);
  TE_CHECK(ring.LoadCqHead() == ring.LoadCqTail());
  TE_CHECK(CqAvailable(ring) == 0);
  TE_CHECK(PeekBatchCqe(ring, batch, std::size(batch)) == 0);
  TE_CHECK((ring.LoadSqFlags() & IORING_SQ_CQ_OVERFLOW) == 0);
  TE_CHECK(ring.LoadSqDropped() == 0);
  for (std::size_t i = 0; i < kTotalOps; ++i) {
    TE_CHECK(seen[i]);
  }

  std::printf(
      "Real overflow batch test: sq=%u cq=%u submitted=%zu reaped=%zu "
      "saw_overflow_flag=%d initial_overflow=%u\n",
      ring.sq_entries(), ring.cq_entries(), kTotalOps, reaped,
      saw_overflow_flag ? 1 : 0, initial_overflow);
}

}  // namespace

int main() {
  TestCqeViewFlagsAndBufferId();
  TestPeekBatchEdgeCases();
  TestWrapAroundIndices();
  TestFlushCqOverflowWithFn();
  TestRealIoUringOverflowBatchReap();
  std::printf("te_io_uring_cqe_test PASSED\n");
  return 0;
}
