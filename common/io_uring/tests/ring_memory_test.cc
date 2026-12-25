#include "ring_memory.h"

#include <linux/io_uring.h>
#include <sys/mman.h>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <vector>

#include "sys_uring.h"

#define TE_CHECK(expr)                                                     \
  do {                                                                     \
    if (!(expr)) {                                                         \
      std::fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__,        \
                   __LINE__, #expr);                                       \
      std::abort();                                                        \
    }                                                                      \
  } while (false)

namespace {

bool IsPowerOfTwo(std::uint32_t v) noexcept {
  return v != 0 && (v & (v - 1)) == 0;
}

struct MappingRecord {
  void* ptr = nullptr;
  std::size_t length = 0;
};

struct HookState {
  int mmap_calls = 0;
  int munmap_calls = 0;
  int close_calls = 0;
  int last_closed_fd = -1;
  int fail_on_mmap_call = 0;  // 1-indexed; 0 = never fail
  int fail_errno = ENOMEM;
  bool clobber_errno_in_cleanup = false;
  std::vector<off_t> mmap_offsets;
  std::vector<std::size_t> mmap_lengths;
  std::vector<MappingRecord> active_mappings;
  std::vector<MappingRecord> unmapped_history;
  struct io_uring_params params{};
  std::weak_ptr<te::io_uring::detail::RingToken> token_observed_at_close;
  bool had_token_at_close = false;
  bool token_alive_at_close = true;
};

HookState* g_hooks = nullptr;

void PopulateHeader(void* base, std::size_t length, off_t offset,
                    const struct io_uring_params& params) {
  auto* bytes = static_cast<std::uint8_t*>(base);
  auto write_u32 = [bytes, length](std::size_t off, std::uint32_t value) {
    TE_CHECK(off + sizeof(std::uint32_t) <= length);
    std::memcpy(bytes + off, &value, sizeof(value));
  };

  if (offset == static_cast<off_t>(IORING_OFF_SQ_RING)) {
    write_u32(params.sq_off.ring_entries, params.sq_entries);
    write_u32(params.sq_off.ring_mask, params.sq_entries - 1);
    if ((params.features & IORING_FEAT_SINGLE_MMAP) != 0) {
      write_u32(params.cq_off.ring_entries, params.cq_entries);
      write_u32(params.cq_off.ring_mask, params.cq_entries - 1);
    }
  } else if (offset == static_cast<off_t>(IORING_OFF_CQ_RING)) {
    write_u32(params.cq_off.ring_entries, params.cq_entries);
    write_u32(params.cq_off.ring_mask, params.cq_entries - 1);
  }
}

void* FakeMmap(void* /*addr*/, std::size_t length, int prot, int flags,
               int /*fd*/, off_t offset) {
  TE_CHECK(g_hooks != nullptr);
  TE_CHECK(prot == (PROT_READ | PROT_WRITE));
  TE_CHECK(flags == (MAP_SHARED | MAP_POPULATE));

  ++g_hooks->mmap_calls;
  g_hooks->mmap_offsets.push_back(offset);
  g_hooks->mmap_lengths.push_back(length);

  if (g_hooks->fail_on_mmap_call == g_hooks->mmap_calls) {
    errno = g_hooks->fail_errno;
    return MAP_FAILED;
  }

  void* ptr = ::mmap(nullptr, length, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (ptr == MAP_FAILED) {
    return MAP_FAILED;
  }
  PopulateHeader(ptr, length, offset, g_hooks->params);
  g_hooks->active_mappings.push_back({ptr, length});
  return ptr;
}

int FakeMunmap(void* addr, std::size_t length) {
  TE_CHECK(g_hooks != nullptr);
  ++g_hooks->munmap_calls;

  auto it = std::find_if(
      g_hooks->active_mappings.begin(), g_hooks->active_mappings.end(),
      [addr, length](const MappingRecord& rec) {
        return rec.ptr == addr && rec.length == length;
      });
  TE_CHECK(it != g_hooks->active_mappings.end());
  g_hooks->active_mappings.erase(it);
  g_hooks->unmapped_history.push_back({addr, length});

  const int ret = ::munmap(addr, length);
  if (g_hooks->clobber_errno_in_cleanup) {
    errno = EBADF;
  }
  return ret;
}

int FakeClose(int fd) {
  TE_CHECK(g_hooks != nullptr);
  ++g_hooks->close_calls;
  g_hooks->last_closed_fd = fd;
  if (auto tok = g_hooks->token_observed_at_close.lock()) {
    g_hooks->had_token_at_close = true;
    g_hooks->token_alive_at_close = tok->is_alive();
  }
  if (g_hooks->clobber_errno_in_cleanup) {
    errno = EIO;
  }
  return 0;
}

te::io_uring::detail::RingMemoryHooks MakeFakeHooks() {
  return {&FakeMmap, &FakeMunmap, &FakeClose};
}

struct io_uring_params MakeSyntheticParams(std::uint32_t sq_entries,
                                           std::uint32_t cq_entries,
                                           std::uint32_t features) {
  struct io_uring_params p{};
  p.sq_entries = sq_entries;
  p.cq_entries = cq_entries;
  p.features = features;

  p.sq_off.head = 0;
  p.sq_off.tail = 4;
  p.sq_off.ring_mask = 8;
  p.sq_off.ring_entries = 12;
  p.sq_off.flags = 16;
  p.sq_off.dropped = 20;
  p.sq_off.array = 64;

  p.cq_off.head = 24;
  p.cq_off.tail = 28;
  p.cq_off.ring_mask = 32;
  p.cq_off.ring_entries = 36;
  p.cq_off.overflow = 40;
  p.cq_off.cqes = 128;
  return p;
}

void TestRealNonPowerOfTwoEntries() {
  using namespace te::io_uring;
  using namespace te::io_uring::detail;

  struct io_uring_params params{};
  const int fd = IoUringSetup(13, &params);
  TE_CHECK(fd >= 0);

  auto mem_or = RingMemory::Map(fd, params, /*owns_fd=*/true);
  TE_CHECK(mem_or.ok());
  RingMemory mem = std::move(*mem_or);

  TE_CHECK(mem.is_valid());
  TE_CHECK(static_cast<bool>(mem));
  TE_CHECK(mem.ring_fd() == fd);
  TE_CHECK(mem.sq_entries() == params.sq_entries);
  TE_CHECK(mem.cq_entries() == params.cq_entries);
  TE_CHECK(mem.sq_entries() >= 13U);
  TE_CHECK(IsPowerOfTwo(mem.sq_entries()));
  TE_CHECK(IsPowerOfTwo(mem.cq_entries()));
  TE_CHECK(mem.sq_ring_mask() == mem.sq_entries() - 1);
  TE_CHECK(mem.cq_ring_mask() == mem.cq_entries() - 1);

  TE_CHECK(mem.features() == params.features);
  TE_CHECK(mem.is_single_mmap() ==
           ((params.features & IORING_FEAT_SINGLE_MMAP) != 0));
  TE_CHECK(mem.shares_cq_mapping() == mem.is_single_mmap());
  TE_CHECK(mem.has_nodrop() == ((params.features & IORING_FEAT_NODROP) != 0));
#ifdef IORING_FEAT_EXT_ARG
  TE_CHECK(mem.has_ext_arg() == ((params.features & IORING_FEAT_EXT_ARG) != 0));
#else
  TE_CHECK(!mem.has_ext_arg());
#endif

  TE_CHECK(mem.sqes() != nullptr);
  TE_CHECK(mem.cqes() != nullptr);
  TE_CHECK(mem.sq_array() != nullptr);
  TE_CHECK(mem.sq_ring_size() > 0);
  TE_CHECK(mem.cq_ring_size() > 0);
  TE_CHECK(mem.sqes_size() ==
           params.sq_entries * sizeof(struct io_uring_sqe));

  TE_CHECK(mem.LoadSqHead() == 0U);
  TE_CHECK(mem.LoadSqTail() == 0U);
  TE_CHECK(mem.LoadSqDropped() == 0U);
  TE_CHECK(mem.LoadCqHead() == 0U);
  TE_CHECK(mem.LoadCqTail() == 0U);
  TE_CHECK(mem.LoadCqOverflow() == 0U);
  (void)mem.LoadSqFlags();

  // Exercise StoreSqTail / StoreCqHead and restore to 0 without submitting.
  mem.StoreSqTail(0U);
  mem.StoreCqHead(0U);
  mem.StoreSqArrayEntry(0U, 0U);

  auto weak = mem.weak_token();
  TE_CHECK(!weak.expired());
  auto locked = weak.lock();
  TE_CHECK(locked != nullptr);
  TE_CHECK(locked->is_alive());

  mem.Reset();
  TE_CHECK(!mem.is_valid());
  TE_CHECK(mem.ring_fd() == -1);
  TE_CHECK(!locked->is_alive());
  TE_CHECK(!weak.expired());  // Still pinned by local `locked`.
  locked.reset();
  TE_CHECK(weak.expired());

  std::printf(
      "Real io_uring_setup(13): sq_entries=%u cq_entries=%u single_mmap=%d "
      "nodrop=%d ext_arg=%d\n",
      params.sq_entries, params.cq_entries,
      (params.features & IORING_FEAT_SINGLE_MMAP) != 0 ? 1 : 0,
      (params.features & IORING_FEAT_NODROP) != 0 ? 1 : 0,
#ifdef IORING_FEAT_EXT_ARG
      (params.features & IORING_FEAT_EXT_ARG) != 0 ? 1 : 0
#else
      0
#endif
  );
}

void TestSingleMmapAndMoveSemantics() {
  using namespace te::io_uring::detail;

  HookState state;
  state.params = MakeSyntheticParams(16, 64,
                                     IORING_FEAT_SINGLE_MMAP |
                                         IORING_FEAT_NODROP);
  g_hooks = &state;

  std::weak_ptr<RingToken> weak;
  {
    auto mem_or =
        RingMemory::MapWithHooks(77, state.params, /*owns_fd=*/true,
                                 MakeFakeHooks());
    TE_CHECK(mem_or.ok());
    RingMemory mem1 = std::move(*mem_or);

    TE_CHECK(state.mmap_calls == 2);
    TE_CHECK(state.mmap_offsets.size() == 2);
    TE_CHECK(state.mmap_offsets[0] == static_cast<off_t>(IORING_OFF_SQ_RING));
    TE_CHECK(state.mmap_offsets[1] == static_cast<off_t>(IORING_OFF_SQES));

    const std::size_t expected_sq =
        state.params.sq_off.array +
        state.params.sq_entries * sizeof(std::uint32_t);
    const std::size_t expected_cq =
        state.params.cq_off.cqes +
        state.params.cq_entries * sizeof(struct io_uring_cqe);
    TE_CHECK(expected_cq > expected_sq);
    TE_CHECK(state.mmap_lengths[0] == expected_cq);
    TE_CHECK(mem1.sq_ring_size() == expected_cq);
    TE_CHECK(mem1.cq_ring_size() == expected_cq);

    TE_CHECK(mem1.is_single_mmap());
    TE_CHECK(mem1.shares_cq_mapping());
    TE_CHECK(mem1.has_nodrop());
    TE_CHECK(!mem1.has_ext_arg());

    weak = mem1.weak_token();
    state.token_observed_at_close = weak;
    TE_CHECK(!weak.expired());

    // Move-construct.
    RingMemory mem2(std::move(mem1));
    TE_CHECK(!mem1.is_valid());
    TE_CHECK(mem1.ring_fd() == -1);
    TE_CHECK(mem1.weak_token().expired());
    TE_CHECK(mem2.is_valid());
    TE_CHECK(mem2.ring_fd() == 77);
    TE_CHECK(!weak.expired());

    // Move-assign.
    RingMemory mem3;
    mem3 = std::move(mem2);
    TE_CHECK(!mem2.is_valid());
    TE_CHECK(mem3.is_valid());
    TE_CHECK(mem3.ring_fd() == 77);
    TE_CHECK(!weak.expired());
    TE_CHECK(state.munmap_calls == 0);
    TE_CHECK(state.close_calls == 0);
  }

  TE_CHECK(weak.expired());
  TE_CHECK(state.munmap_calls == 2);  // Shared SQ/CQ unmapped exactly once.
  TE_CHECK(state.active_mappings.empty());
  TE_CHECK(state.close_calls == 1);
  TE_CHECK(state.last_closed_fd == 77);
  TE_CHECK(state.had_token_at_close);
  TE_CHECK(!state.token_alive_at_close);  // Marked closing before close(fd).

  g_hooks = nullptr;
}

void TestDualMmapAndAtomicHelpers() {
  using namespace te::io_uring::detail;

  HookState state;
  // Explicitly omit IORING_FEAT_SINGLE_MMAP to verify dual-region mapping.
  state.params = MakeSyntheticParams(16, 32, 0U);
  g_hooks = &state;

  std::weak_ptr<RingToken> weak;
  {
    auto mem_or =
        RingMemory::MapWithHooks(88, state.params, /*owns_fd=*/true,
                                 MakeFakeHooks());
    TE_CHECK(mem_or.ok());
    RingMemory mem = std::move(*mem_or);

    TE_CHECK(state.mmap_calls == 3);
    TE_CHECK(state.mmap_offsets[0] == static_cast<off_t>(IORING_OFF_SQ_RING));
    TE_CHECK(state.mmap_offsets[1] == static_cast<off_t>(IORING_OFF_CQ_RING));
    TE_CHECK(state.mmap_offsets[2] == static_cast<off_t>(IORING_OFF_SQES));

    TE_CHECK(!mem.is_single_mmap());
    TE_CHECK(!mem.shares_cq_mapping());
    TE_CHECK(!mem.has_nodrop());
    TE_CHECK(!mem.has_ext_arg());
    TE_CHECK(mem.sq_entries() == 16U);
    TE_CHECK(mem.cq_entries() == 32U);
    TE_CHECK(mem.sq_ring_mask() == 15U);
    TE_CHECK(mem.cq_ring_mask() == 31U);

    // Distinct active mappings for SQ and CQ.
    TE_CHECK(state.active_mappings.size() == 3);
    auto* sq_bytes = static_cast<std::uint8_t*>(state.active_mappings[0].ptr);
    auto* cq_bytes = static_cast<std::uint8_t*>(state.active_mappings[1].ptr);

    auto write_u32 = [](std::uint8_t* base, std::size_t off,
                        std::uint32_t value) {
      std::memcpy(base + off, &value, sizeof(value));
    };

    write_u32(sq_bytes, state.params.sq_off.head, 0x11111111U);
    write_u32(sq_bytes, state.params.sq_off.tail, 0x22222222U);
    write_u32(sq_bytes, state.params.sq_off.flags, 0x33333333U);
    write_u32(sq_bytes, state.params.sq_off.dropped, 0x44444444U);

    write_u32(cq_bytes, state.params.cq_off.head, 0x55555555U);
    write_u32(cq_bytes, state.params.cq_off.tail, 0x66666666U);
    write_u32(cq_bytes, state.params.cq_off.overflow, 0x77777777U);

    TE_CHECK(mem.LoadSqHead() == 0x11111111U);
    TE_CHECK(mem.LoadSqTail() == 0x22222222U);
    TE_CHECK(mem.LoadSqFlags() == 0x33333333U);
    TE_CHECK(mem.LoadSqDropped() == 0x44444444U);

    TE_CHECK(mem.LoadCqHead() == 0x55555555U);
    TE_CHECK(mem.LoadCqTail() == 0x66666666U);
    TE_CHECK(mem.LoadCqOverflow() == 0x77777777U);

    mem.StoreSqTail(0xAAAAAAAAU);
    mem.StoreCqHead(0xBBBBBBBBU);
    mem.StoreSqArrayEntry(5U, 12U);
    TE_CHECK(mem.LoadSqTail() == 0xAAAAAAAAU);
    TE_CHECK(mem.LoadCqHead() == 0xBBBBBBBBU);
    TE_CHECK(AtomicLoadRelaxed(&mem.sq_array()[5U]) == 12U);

    weak = mem.weak_token();
    state.token_observed_at_close = weak;
  }

  TE_CHECK(weak.expired());
  TE_CHECK(state.munmap_calls == 3);
  TE_CHECK(state.active_mappings.empty());
  TE_CHECK(state.close_calls == 1);
  TE_CHECK(state.last_closed_fd == 88);
  TE_CHECK(state.had_token_at_close);
  TE_CHECK(!state.token_alive_at_close);

  g_hooks = nullptr;
}

void TestPartialMmapFailureCleanup() {
  using namespace te::io_uring;
  using namespace te::io_uring::detail;

  // 1) Fail on SQ mmap (owns_fd = true).
  {
    HookState state;
    state.params = MakeSyntheticParams(16, 32, IORING_FEAT_SINGLE_MMAP);
    state.fail_on_mmap_call = 1;
    state.fail_errno = ENOMEM;
    state.clobber_errno_in_cleanup = true;
    g_hooks = &state;

    auto res = RingMemory::MapWithHooks(10, state.params, true, MakeFakeHooks());
    TE_CHECK(!res.ok());
    TE_CHECK(res.status().code() == StatusCode::kResourceExhausted);
    TE_CHECK(res.status().sys_errno() == ENOMEM);
    TE_CHECK(state.munmap_calls == 0);
    TE_CHECK(state.close_calls == 1);
    TE_CHECK(state.active_mappings.empty());
    g_hooks = nullptr;
  }

  // 2) Fail on SQ mmap (owns_fd = false) -> must not close fd.
  {
    HookState state;
    state.params = MakeSyntheticParams(16, 32, IORING_FEAT_SINGLE_MMAP);
    state.fail_on_mmap_call = 1;
    state.fail_errno = EPERM;
    g_hooks = &state;

    auto res =
        RingMemory::MapWithHooks(11, state.params, false, MakeFakeHooks());
    TE_CHECK(!res.ok());
    TE_CHECK(res.status().code() == StatusCode::kPermissionDenied);
    TE_CHECK(res.status().sys_errno() == EPERM);
    TE_CHECK(state.munmap_calls == 0);
    TE_CHECK(state.close_calls == 0);
    TE_CHECK(state.active_mappings.empty());
    g_hooks = nullptr;
  }

  // 3) Dual mmap: fail on CQ mmap -> SQ unmapped once, fd closed.
  {
    HookState state;
    state.params = MakeSyntheticParams(16, 32, 0U);
    state.fail_on_mmap_call = 2;
    state.fail_errno = ENOMEM;
    state.clobber_errno_in_cleanup = true;
    g_hooks = &state;

    auto res = RingMemory::MapWithHooks(12, state.params, true, MakeFakeHooks());
    TE_CHECK(!res.ok());
    TE_CHECK(res.status().sys_errno() == ENOMEM);
    TE_CHECK(state.munmap_calls == 1);
    TE_CHECK(state.close_calls == 1);
    TE_CHECK(state.active_mappings.empty());
    g_hooks = nullptr;
  }

  // 4) Single mmap: fail on SQEs mmap -> shared region unmapped once.
  {
    HookState state;
    state.params = MakeSyntheticParams(16, 32, IORING_FEAT_SINGLE_MMAP);
    state.fail_on_mmap_call = 2;
    state.fail_errno = EINVAL;
    state.clobber_errno_in_cleanup = true;
    g_hooks = &state;

    auto res = RingMemory::MapWithHooks(13, state.params, true, MakeFakeHooks());
    TE_CHECK(!res.ok());
    TE_CHECK(res.status().code() == StatusCode::kInvalidArgument);
    TE_CHECK(res.status().sys_errno() == EINVAL);
    TE_CHECK(state.munmap_calls == 1);
    TE_CHECK(state.close_calls == 1);
    TE_CHECK(state.active_mappings.empty());
    g_hooks = nullptr;
  }

  // 5) Dual mmap: fail on SQEs mmap -> SQ and CQ both unmapped once each.
  {
    HookState state;
    state.params = MakeSyntheticParams(16, 32, 0U);
    state.fail_on_mmap_call = 3;
    state.fail_errno = ENOMEM;
    state.clobber_errno_in_cleanup = true;
    g_hooks = &state;

    auto res = RingMemory::MapWithHooks(14, state.params, true, MakeFakeHooks());
    TE_CHECK(!res.ok());
    TE_CHECK(res.status().sys_errno() == ENOMEM);
    TE_CHECK(state.munmap_calls == 2);
    TE_CHECK(state.close_calls == 1);
    TE_CHECK(state.active_mappings.empty());
    g_hooks = nullptr;
  }

  // 6) Invalid fd, misaligned/out-of-bounds offsets, and zero entries.
  {
    HookState state;
    state.params = MakeSyntheticParams(16, 32, IORING_FEAT_SINGLE_MMAP);
    g_hooks = &state;

    auto bad_fd =
        RingMemory::MapWithHooks(-1, state.params, true, MakeFakeHooks());
    TE_CHECK(!bad_fd.ok());
    TE_CHECK(bad_fd.status().code() == StatusCode::kBadFileDescriptor);
    TE_CHECK(state.close_calls == 0);

    state.params.sq_off.array = std::numeric_limits<std::uint32_t>::max();
    auto misaligned_sq =
        RingMemory::MapWithHooks(15, state.params, true, MakeFakeHooks());
    TE_CHECK(!misaligned_sq.ok());
    TE_CHECK(misaligned_sq.status().code() == StatusCode::kInvalidArgument);
    TE_CHECK(state.mmap_calls == 0);
    TE_CHECK(state.close_calls == 1);

    state.params = MakeSyntheticParams(16, 32, IORING_FEAT_SINGLE_MMAP);
    state.params.sq_off.dropped = 4096;
    auto oob_sq =
        RingMemory::MapWithHooks(16, state.params, true, MakeFakeHooks());
    TE_CHECK(!oob_sq.ok());
    TE_CHECK(oob_sq.status().code() == StatusCode::kInvalidArgument);
    TE_CHECK(state.mmap_calls == 0);
    TE_CHECK(state.close_calls == 2);

    state.params = MakeSyntheticParams(0, 32, IORING_FEAT_SINGLE_MMAP);
    auto zero_sq =
        RingMemory::MapWithHooks(17, state.params, true, MakeFakeHooks());
    TE_CHECK(!zero_sq.ok());
    TE_CHECK(zero_sq.status().code() == StatusCode::kInvalidArgument);
    TE_CHECK(state.close_calls == 3);

    g_hooks = nullptr;
  }
}

}  // namespace

int main() {
  TestRealNonPowerOfTwoEntries();
  TestSingleMmapAndMoveSemantics();
  TestDualMmapAndAtomicHelpers();
  TestPartialMmapFailureCleanup();
  std::printf("te_io_uring_ring_memory_test PASSED\n");
  return 0;
}
