#include "te/io_uring/fixed_buffers.h"

// Verify public header does not leak <linux/io_uring.h> or IORING_* / IOSQE_*
// macros.
#if defined(LINUX_IO_URING_H) || defined(IORING_REGISTER_BUFFERS) ||     \
    defined(IORING_UNREGISTER_BUFFERS) || defined(IORING_OP_READ_FIXED) || \
    defined(IORING_OP_WRITE_FIXED) || defined(IOSQE_IO_LINK) ||          \
    defined(IOSQE_FIXED_FILE)
#error "Public te/io_uring/fixed_buffers.h must not leak <linux/io_uring.h> macros"
#endif

#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <vector>

#include "sys_uring.h"
#include "te/io_uring/io_ring.h"

#define TE_CHECK(expr)                                                  \
  do {                                                                  \
    if (!(expr)) {                                                      \
      std::fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__,     \
                   __LINE__, #expr);                                    \
      std::abort();                                                     \
    }                                                                   \
  } while (false)

namespace {

using te::io_uring::CqeView;
using te::io_uring::FixedBufferLease;
using te::io_uring::FixedBuffers;
using te::io_uring::IoUring;
using te::io_uring::Opcode;
using te::io_uring::PrepReadFixed;
using te::io_uring::PrepWriteFixed;
using te::io_uring::RingOptions;
using te::io_uring::Sqe;
using te::io_uring::Status;
using te::io_uring::StatusCode;
using te::io_uring::detail::ToKernelOpcode;

struct ScopedTempFile {
  int fd = -1;

  ScopedTempFile() {
    char tmpl[] = "/tmp/te_io_uring_fixed_buffers_XXXXXX";
    fd = ::mkstemp(tmpl);
    TE_CHECK(fd >= 0);
    TE_CHECK(::unlink(tmpl) == 0);
  }

  ~ScopedTempFile() noexcept {
    if (fd >= 0) {
      ::close(fd);
    }
  }

  ScopedTempFile(const ScopedTempFile&) = delete;
  ScopedTempFile& operator=(const ScopedTempFile&) = delete;
};

std::unique_ptr<IoUring> MakeRing(std::uint32_t entries = 32) {
  RingOptions opts;
  opts.entries = entries;
  auto res = IoUring::Create(opts);
  TE_CHECK(res.ok());
  return std::move(*res);
}

std::vector<CqeView> WaitAndReap(IoUring& ring, std::size_t expected) {
  std::vector<CqeView> all;
  all.reserve(expected);
  CqeView buf[16];
  while (all.size() < expected) {
    const std::size_t need = expected - all.size();
    auto sub = ring.SubmitAndWait(static_cast<std::uint32_t>(need),
                                  std::chrono::seconds(2));
    TE_CHECK(sub.ok());
    const std::size_t n =
        ring.PeekBatchCqe(buf, std::min(need, sizeof(buf) / sizeof(buf[0])));
    TE_CHECK(n > 0);
    all.insert(all.end(), buf, buf + n);
    ring.CqAdvance(n);
  }
  return all;
}

std::size_t QueryPageSize() {
  const long sz = ::sysconf(_SC_PAGESIZE);
  return sz > 0 ? static_cast<std::size_t>(sz) : 4096U;
}

void FillPattern(void* buf, std::size_t len, std::uint8_t seed) {
  auto* bytes = static_cast<std::uint8_t*>(buf);
  for (std::size_t i = 0; i < len; ++i) {
    bytes[i] = static_cast<std::uint8_t>((i * 41U + seed * 17U) & 0xFFU);
  }
}

void TestPrepHelpersAndNullSafety() {
  std::uint8_t dummy = 0;
  PrepReadFixed(nullptr, 3, &dummy, 1, 0, 0, 1);
  PrepWriteFixed(nullptr, 3, &dummy, 1, 0, 0, 2);

  Sqe sqe;
  Sqe expected;

  std::memset(&sqe, 0xAA, sizeof(sqe));
  PrepReadFixed(&sqe, 7, &dummy, 512, 4096, 3, 0x1234ULL);
  std::memset(&expected, 0, sizeof(expected));
  expected.opcode = ToKernelOpcode(Opcode::kReadFixed);
  expected.fd = 7;
  expected.addr =
      static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&dummy));
  expected.len = 512;
  expected.off = 4096;
  expected.buf_index = 3;
  expected.user_data = 0x1234ULL;
  TE_CHECK(std::memcmp(&sqe, &expected, sizeof(Sqe)) == 0);

  std::memset(&sqe, 0x55, sizeof(sqe));
  PrepWriteFixed(&sqe, 9, &dummy, 256, 8192, 5, 0x5678ULL);
  std::memset(&expected, 0, sizeof(expected));
  expected.opcode = ToKernelOpcode(Opcode::kWriteFixed);
  expected.fd = 9;
  expected.addr =
      static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&dummy));
  expected.len = 256;
  expected.off = 8192;
  expected.buf_index = 5;
  expected.user_data = 0x5678ULL;
  TE_CHECK(std::memcmp(&sqe, &expected, sizeof(Sqe)) == 0);
}

void TestValidationErrors() {
  auto ring = MakeRing();

  {
    auto res = FixedBuffers::Create(*ring, 0, 4096);
    TE_CHECK(!res.ok());
    TE_CHECK(res.status().code() == StatusCode::kInvalidArgument);
  }
  {
    auto res = FixedBuffers::Create(*ring, 4, 0);
    TE_CHECK(!res.ok());
    TE_CHECK(res.status().code() == StatusCode::kInvalidArgument);
  }
  {
    auto res = FixedBuffers::Create(*ring, 65537, 4096);
    TE_CHECK(!res.ok());
    TE_CHECK(res.status().code() == StatusCode::kInvalidArgument);
  }
  {
    auto res = FixedBuffers::Create(
        *ring, 2, (std::numeric_limits<std::size_t>::max() / 2) + 1);
    TE_CHECK(!res.ok());
    TE_CHECK(res.status().code() == StatusCode::kInvalidArgument);
  }
}

void TestRegisterFailureCleansUp() {
  auto ring = MakeRing();

  // On Linux 6.8, IORING_REGISTER_BUFFERS caps entries at
  // IORING_MAX_REG_BUFFERS (16384; raised from UIO_MAXIOV=1024 in Linux 5.13).
  // Passing 16385 forces a real kernel -EINVAL failure after allocation.
  auto too_many = FixedBuffers::Create(*ring, 16385, 64);
  TE_CHECK(!too_many.ok());
  TE_CHECK(too_many.status().code() == StatusCode::kInvalidArgument);

  // Subsequent valid registration succeeds cleanly.
  auto first_or = FixedBuffers::Create(*ring, 2, 4096);
  TE_CHECK(first_or.ok());
  auto first = std::move(*first_or);
  TE_CHECK(first->is_registered());

  // Duplicate registration on the same ring fails with -EBUSY. Failed
  // Create() must free its allocations without calling UNREGISTER (which would
  // disturb `first`).
  auto dup = FixedBuffers::Create(*ring, 2, 4096);
  TE_CHECK(!dup.ok());
  TE_CHECK(dup.status().code() == StatusCode::kBusy);
  TE_CHECK(first->is_registered());

  ScopedTempFile file;
  auto lease_or = first->Acquire();
  TE_CHECK(lease_or.ok());
  FillPattern(lease_or->data(), 128, 55);
  Sqe* sqe = ring->GetSqe();
  TE_CHECK(sqe != nullptr);
  PrepWriteFixed(sqe, file.fd, lease_or->data(), 128, 0, lease_or->index(), 88);
  auto cqes = WaitAndReap(*ring, 1);
  TE_CHECK(cqes[0].user_data() == 88);
  TE_CHECK(cqes[0].res() == 128);
  TE_CHECK(first->Release(lease_or->index()).ok());
}

void TestPageAlignmentAndZeroInit() {
  const std::size_t page_size = QueryPageSize();
  auto ring = MakeRing();
  constexpr std::size_t kCount = 4;
  constexpr std::size_t kSize = 3000;  // Non-multiple of page size.

  auto bufs_or = FixedBuffers::Create(*ring, kCount, kSize);
  TE_CHECK(bufs_or.ok());
  auto bufs = std::move(*bufs_or);

  TE_CHECK(bufs->is_registered());
  TE_CHECK(bufs->buffer_count() == kCount);
  TE_CHECK(bufs->buffer_size() == kSize);
  TE_CHECK(bufs->inflight_count() == 0);

  std::vector<FixedBufferLease> leases;
  for (std::size_t i = 0; i < kCount; ++i) {
    auto lease_or = bufs->Acquire();
    TE_CHECK(lease_or.ok());
    FixedBufferLease lease = *lease_or;
    TE_CHECK(lease.data() != nullptr);
    TE_CHECK(lease.size() == kSize);
    TE_CHECK(reinterpret_cast<std::uintptr_t>(lease.data()) % page_size == 0);

    const auto* bytes = static_cast<const std::uint8_t*>(lease.data());
    for (std::size_t b = 0; b < kSize; ++b) {
      TE_CHECK(bytes[b] == 0);
    }
    leases.push_back(lease);
  }

  for (const auto& lease : leases) {
    TE_CHECK(bufs->Release(lease.index()).ok());
  }
  TE_CHECK(bufs->inflight_count() == 0);
}

void TestRoundTripFileIo() {
  ScopedTempFile file;
  auto ring = MakeRing();
  constexpr std::size_t kCount = 4;
  constexpr std::size_t kSize = 4096;

  auto bufs_or = FixedBuffers::Create(*ring, kCount, kSize);
  TE_CHECK(bufs_or.ok());
  auto bufs = std::move(*bufs_or);

  auto w0_or = bufs->Acquire();
  auto w1_or = bufs->Acquire();
  auto r0_or = bufs->Acquire();
  auto r1_or = bufs->Acquire();
  TE_CHECK(w0_or.ok() && w1_or.ok() && r0_or.ok() && r1_or.ok());
  TE_CHECK(bufs->inflight_count() == 4);

  FillPattern(w0_or->data(), kSize, 11);
  FillPattern(w1_or->data(), 1234, 29);
  std::memset(r0_or->data(), 0xEE, kSize);
  std::memset(r1_or->data(), 0xDD, kSize);

  Sqe* s0 = ring->GetSqe();
  TE_CHECK(s0 != nullptr);
  PrepWriteFixed(s0, file.fd, w0_or->data(), kSize, 0, w0_or->index(), 101);

  Sqe* s1 = ring->GetSqe();
  TE_CHECK(s1 != nullptr);
  PrepWriteFixed(s1, file.fd, w1_or->data(), 1234, 8192, w1_or->index(), 102);

  auto wcqes = WaitAndReap(*ring, 2);
  for (const auto& cqe : wcqes) {
    if (cqe.user_data() == 101) {
      TE_CHECK(cqe.res() == static_cast<std::int32_t>(kSize));
    } else {
      TE_CHECK(cqe.user_data() == 102);
      TE_CHECK(cqe.res() == 1234);
    }
  }

  Sqe* s2 = ring->GetSqe();
  TE_CHECK(s2 != nullptr);
  PrepReadFixed(s2, file.fd, r0_or->data(), kSize, 0, r0_or->index(), 201);

  Sqe* s3 = ring->GetSqe();
  TE_CHECK(s3 != nullptr);
  PrepReadFixed(s3, file.fd, r1_or->data(), 1234, 8192, r1_or->index(), 202);

  auto rcqes = WaitAndReap(*ring, 2);
  for (const auto& cqe : rcqes) {
    if (cqe.user_data() == 201) {
      TE_CHECK(cqe.res() == static_cast<std::int32_t>(kSize));
    } else {
      TE_CHECK(cqe.user_data() == 202);
      TE_CHECK(cqe.res() == 1234);
    }
  }

  TE_CHECK(std::memcmp(r0_or->data(), w0_or->data(), kSize) == 0);
  TE_CHECK(std::memcmp(r1_or->data(), w1_or->data(), 1234) == 0);

  TE_CHECK(bufs->Release(w0_or->index()).ok());
  TE_CHECK(bufs->Release(w1_or->index()).ok());
  TE_CHECK(bufs->Release(r0_or->index()).ok());
  TE_CHECK(bufs->Release(r1_or->index()).ok());
  TE_CHECK(bufs->inflight_count() == 0);
}

void TestAcquireExhaustionAndReleaseErrors() {
  auto ring = MakeRing();
  constexpr std::size_t kCount = 3;
  auto bufs_or = FixedBuffers::Create(*ring, kCount, 4096);
  TE_CHECK(bufs_or.ok());
  auto bufs = std::move(*bufs_or);

  // Release on unacquired slot and out-of-range slot must fail.
  TE_CHECK(bufs->Release(0).code() == StatusCode::kInvalidArgument);
  TE_CHECK(bufs->Release(kCount).code() == StatusCode::kInvalidArgument);
  TE_CHECK(bufs->Release(999).code() == StatusCode::kInvalidArgument);

  std::vector<FixedBufferLease> held;
  for (std::size_t i = 0; i < kCount; ++i) {
    auto lease_or = bufs->Acquire();
    TE_CHECK(lease_or.ok());
    held.push_back(*lease_or);
    TE_CHECK(bufs->inflight_count() == i + 1);
  }

  // Pool is exhausted.
  auto extra = bufs->Acquire();
  TE_CHECK(!extra.ok());
  TE_CHECK(extra.status().code() == StatusCode::kResourceExhausted);

  // Release one, verify reuse, verify double release fails.
  const std::uint16_t released_idx = held[1].index();
  TE_CHECK(bufs->Release(released_idx).ok());
  TE_CHECK(bufs->inflight_count() == kCount - 1);
  TE_CHECK(bufs->Release(released_idx).code() == StatusCode::kInvalidArgument);
  TE_CHECK(bufs->inflight_count() == kCount - 1);

  auto reacquired = bufs->Acquire();
  TE_CHECK(reacquired.ok());
  TE_CHECK(reacquired->index() == released_idx);
  TE_CHECK(bufs->inflight_count() == kCount);

  TE_CHECK(bufs->Release(held[0].index()).ok());
  TE_CHECK(bufs->Release(reacquired->index()).ok());
  TE_CHECK(bufs->Release(held[2].index()).ok());
  TE_CHECK(bufs->inflight_count() == 0);
}

void TestUnregisterRefusedWhileInflight() {
  ScopedTempFile file;
  auto ring = MakeRing();
  auto bufs_or = FixedBuffers::Create(*ring, 2, 4096);
  TE_CHECK(bufs_or.ok());
  auto bufs = std::move(*bufs_or);

  auto lease_or = bufs->Acquire();
  TE_CHECK(lease_or.ok());
  TE_CHECK(bufs->inflight_count() == 1);

  // Unregister must refuse while a slot is borrowed.
  Status refused = bufs->Unregister();
  TE_CHECK(!refused.ok());
  TE_CHECK(refused.code() == StatusCode::kBusy);
  TE_CHECK(bufs->is_registered());
  TE_CHECK(bufs->inflight_count() == 1);

  // Borrowed slot must still be registered and usable for fixed I/O.
  FillPattern(lease_or->data(), 512, 73);
  Sqe* sqe = ring->GetSqe();
  TE_CHECK(sqe != nullptr);
  PrepWriteFixed(sqe, file.fd, lease_or->data(), 512, 0, lease_or->index(), 77);
  auto cqes = WaitAndReap(*ring, 1);
  TE_CHECK(cqes[0].user_data() == 77);
  TE_CHECK(cqes[0].res() == 512);

  // After Release, Unregister succeeds and is idempotent.
  TE_CHECK(bufs->Release(lease_or->index()).ok());
  TE_CHECK(bufs->inflight_count() == 0);

  TE_CHECK(bufs->Unregister().ok());
  TE_CHECK(!bufs->is_registered());
  TE_CHECK(!bufs->Acquire().ok());
  TE_CHECK(bufs->Unregister().ok());
}

void TestReversedDestructionOrder() {
  // Case 1: Destroy IoUring first, then explicit Unregister() on FixedBuffers.
  {
    auto ring = MakeRing();
    auto bufs_or = FixedBuffers::Create(*ring, 2, 4096);
    TE_CHECK(bufs_or.ok());
    auto bufs = std::move(*bufs_or);

    ring.reset();
    Status unreg = bufs->Unregister();
    TE_CHECK(unreg.ok());
    TE_CHECK(!bufs->is_registered());
  }

  // Case 2: Destroy ring1 first, create ring2 (potentially reusing the same
  // fd number) with its own FixedBuffers, then destroy bufs1. bufs1 MUST skip
  // IORING_UNREGISTER_BUFFERS so ring2's registered buffers stay intact.
  {
    ScopedTempFile file;
    auto ring1 = MakeRing();
    const int ring1_fd = ring1->ring_fd();
    auto bufs1_or = FixedBuffers::Create(*ring1, 2, 4096);
    TE_CHECK(bufs1_or.ok());
    auto bufs1 = std::move(*bufs1_or);

    // Destroy ring1 BEFORE bufs1.
    ring1.reset();

    auto ring2 = MakeRing();
    auto bufs2_or = FixedBuffers::Create(*ring2, 2, 4096);
    TE_CHECK(bufs2_or.ok());
    auto bufs2 = std::move(*bufs2_or);

    std::printf("reversed destruction: ring1_fd=%d, ring2_fd=%d\n", ring1_fd,
                ring2->ring_fd());

    // Destroy bufs1 while ring2 is live.
    bufs1.reset();

    // ring2's registered buffers must still work cleanly.
    auto lease2_or = bufs2->Acquire();
    TE_CHECK(lease2_or.ok());
    FillPattern(lease2_or->data(), 256, 99);

    Sqe* sqe = ring2->GetSqe();
    TE_CHECK(sqe != nullptr);
    PrepWriteFixed(sqe, file.fd, lease2_or->data(), 256, 0, lease2_or->index(),
                   303);
    auto cqes = WaitAndReap(*ring2, 1);
    TE_CHECK(cqes[0].user_data() == 303);
    TE_CHECK(cqes[0].res() == 256);

    TE_CHECK(bufs2->Release(lease2_or->index()).ok());
  }

  // Case 3: Destroy IoUring first, acquire/release a slot, then rely on
  // ~FixedBuffers() cleanup (no explicit Unregister).
  {
    auto ring = MakeRing();
    auto bufs_or = FixedBuffers::Create(*ring, 2, 4096);
    TE_CHECK(bufs_or.ok());
    auto bufs = std::move(*bufs_or);

    ring.reset();
    auto lease_or = bufs->Acquire();
    TE_CHECK(lease_or.ok());
    std::memset(lease_or->data(), 0x42, lease_or->size());
    TE_CHECK(bufs->Release(lease_or->index()).ok());
  }
}

}  // namespace

int main() {
  TestPrepHelpersAndNullSafety();
  TestValidationErrors();
  TestRegisterFailureCleansUp();
  TestPageAlignmentAndZeroInit();
  TestRoundTripFileIo();
  TestAcquireExhaustionAndReleaseErrors();
  TestUnregisterRefusedWhileInflight();
  TestReversedDestructionOrder();
  std::printf("te_io_uring_fixed_buffers_test PASSED\n");
  return 0;
}
