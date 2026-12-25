#include "te/io_uring/buffer_ring.h"

// Verify public header does not leak <linux/io_uring.h> or IORING_* / IOSQE_*
// macros.
#if defined(LINUX_IO_URING_H) || defined(IORING_REGISTER_PBUF_RING) ||   \
    defined(IORING_UNREGISTER_PBUF_RING) || defined(IORING_OP_RECV) ||    \
    defined(IOSQE_BUFFER_SELECT) || defined(IORING_RECV_MULTISHOT) ||     \
    defined(IOU_PBUF_RING_MMAP) || defined(IORING_MAX_PBUF_RING_ENTRIES)
#error "Public te/io_uring/buffer_ring.h must not leak <linux/io_uring.h> macros"
#endif

#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>

#include "sys_uring.h"
#include "te/io_uring/cqe.h"
#include "te/io_uring/io_ring.h"
#include "te/io_uring/opcodes.h"
#include "te/io_uring/ops_control.h"

#define TE_CHECK(expr)                                                  \
  do {                                                                  \
    if (!(expr)) {                                                      \
      std::fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__,     \
                   __LINE__, #expr);                                    \
      std::abort();                                                     \
    }                                                                   \
  } while (false)

namespace {

using te::io_uring::CancelFlag;
using te::io_uring::CqeView;
using te::io_uring::IoUring;
using te::io_uring::IsBenignCancelResult;
using te::io_uring::kRecvMultishot;
using te::io_uring::Opcode;
using te::io_uring::PrepCancel;
using te::io_uring::PrepRecvMultishotProvided;
using te::io_uring::PrepRecvProvided;
using te::io_uring::ProvidedBufferRing;
using te::io_uring::RecvIoprioFlag;
using te::io_uring::RingOptions;
using te::io_uring::Sqe;
using te::io_uring::SqeFlag;
using te::io_uring::StatusCode;
using te::io_uring::ToCancelFlagBits;
using te::io_uring::ToRecvIoprioBits;
using te::io_uring::ToSqeFlagBits;
using te::io_uring::detail::ToKernelOpcode;

struct ScopedFd {
  int fd = -1;

  explicit ScopedFd(int f = -1) noexcept : fd(f) {}
  ~ScopedFd() noexcept { Reset(); }

  ScopedFd(const ScopedFd&) = delete;
  ScopedFd& operator=(const ScopedFd&) = delete;

  void Reset(int new_fd = -1) noexcept {
    if (fd >= 0) {
      ::close(fd);
    }
    fd = new_fd;
  }
};

struct SocketPair {
  ScopedFd a;
  ScopedFd b;

  SocketPair() {
    int sv[2] = {-1, -1};
    TE_CHECK(::socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    a.Reset(sv[0]);
    b.Reset(sv[1]);
  }
};

std::unique_ptr<IoUring> MakeRing(std::uint32_t entries = 64) {
  RingOptions opts;
  opts.entries = entries;
  auto res = IoUring::Create(opts);
  TE_CHECK(res.ok());
  return std::move(*res);
}

std::chrono::nanoseconds RemainingUntil(
    std::chrono::steady_clock::time_point deadline) {
  const auto now = std::chrono::steady_clock::now();
  if (now >= deadline) {
    return std::chrono::nanoseconds::zero();
  }
  return std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - now);
}

std::vector<CqeView> WaitAndReap(IoUring& ring, std::size_t expected,
                                 std::chrono::nanoseconds timeout =
                                     std::chrono::seconds(2)) {
  std::vector<CqeView> all;
  all.reserve(expected);
  CqeView buf[16];
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (all.size() < expected) {
    const std::size_t need = expected - all.size();
    auto sub = ring.SubmitAndWait(static_cast<std::uint32_t>(need),
                                  RemainingUntil(deadline));
    TE_CHECK(sub.ok());
    const std::size_t n =
        ring.PeekBatchCqe(buf, std::min(need, sizeof(buf) / sizeof(buf[0])));
    TE_CHECK(n > 0);
    all.insert(all.end(), buf, buf + n);
    ring.CqAdvance(n);
  }
  return all;
}

bool ProbeKernelPbufRingSupport() {
  auto ring = MakeRing();
  auto res = ProvidedBufferRing::Create(*ring, 1, 8, 64);
  if (res.ok()) {
    return true;
  }
  const StatusCode code = res.status().code();
  if (code == StatusCode::kInvalidArgument ||
      code == StatusCode::kNotSupported) {
    return false;
  }
  TE_CHECK(false && "unexpected error probing IORING_REGISTER_PBUF_RING");
  return false;
}

std::size_t QueryPageSize() {
  const long sz = ::sysconf(_SC_PAGESIZE);
  return sz > 0 ? static_cast<std::size_t>(sz) : 4096U;
}

void SendBytes(int fd, const void* data, std::size_t len) {
  const auto* ptr = static_cast<const char*>(data);
  std::size_t sent = 0;
  while (sent < len) {
    const ssize_t n = ::send(fd, ptr + sent, len - sent, 0);
    TE_CHECK(n > 0);
    sent += static_cast<std::size_t>(n);
  }
}

void TestPrepHelpersAndNullSafety() {
  PrepRecvProvided(nullptr, 3, 64, 1, 0, 5);
  PrepRecvMultishotProvided(nullptr, 3, 64, 1, 0, 6);

  static_assert(ToRecvIoprioBits(RecvIoprioFlag::kNone) == 0);
  static_assert(ToRecvIoprioBits(RecvIoprioFlag::kMultishot) == kRecvMultishot);

  Sqe sqe;
  Sqe expected;

  std::memset(&sqe, 0xAA, sizeof(sqe));
  PrepRecvProvided(&sqe, 7, 128, 3, 0x40U, 0x1234ULL);
  std::memset(&expected, 0, sizeof(expected));
  expected.opcode = ToKernelOpcode(Opcode::kRecv);
  expected.flags = ToSqeFlagBits(SqeFlag::kBufferSelect);
  expected.fd = 7;
  expected.addr = 0;
  expected.len = 128;
  expected.msg_flags = 0x40U;
  expected.buf_group = 3;
  expected.user_data = 0x1234ULL;
  TE_CHECK(std::memcmp(&sqe, &expected, sizeof(Sqe)) == 0);

  std::memset(&sqe, 0x55, sizeof(sqe));
  PrepRecvMultishotProvided(&sqe, 9, 256, 5, 0x80U, 0x5678ULL);
  std::memset(&expected, 0, sizeof(expected));
  expected.opcode = ToKernelOpcode(Opcode::kRecv);
  expected.flags = ToSqeFlagBits(SqeFlag::kBufferSelect);
  expected.ioprio = kRecvMultishot;
  expected.fd = 9;
  expected.addr = 0;
  expected.len = 256;
  expected.msg_flags = 0x80U;
  expected.buf_group = 5;
  expected.user_data = 0x5678ULL;
  TE_CHECK(std::memcmp(&sqe, &expected, sizeof(Sqe)) == 0);
}

void TestValidationErrors() {
  auto ring = MakeRing();

  auto expect_invalid = [&ring](std::uint16_t group, std::uint32_t entries,
                                std::uint32_t size) {
    auto res = ProvidedBufferRing::Create(*ring, group, entries, size);
    TE_CHECK(!res.ok());
    TE_CHECK(res.status().code() == StatusCode::kInvalidArgument);
  };

  expect_invalid(1, 0, 64);
  expect_invalid(1, 3, 64);
  expect_invalid(1, 6, 64);
  expect_invalid(1, 32769, 64);
  expect_invalid(1, 65536, 64);
  expect_invalid(1, 8, 0);

  // A valid registration still succeeds after validation failures, unless the
  // host kernel rejects IORING_REGISTER_PBUF_RING outright.
  auto valid = ProvidedBufferRing::Create(*ring, 1, 8, 64);
  if (!valid.ok()) {
    const StatusCode code = valid.status().code();
    TE_CHECK(code == StatusCode::kInvalidArgument ||
             code == StatusCode::kNotSupported);
    return;
  }
  TE_CHECK((*valid)->is_registered());
}

void TestCreateQueryAndRecycleGuards() {
  const std::size_t page_size = QueryPageSize();
  auto ring = MakeRing();
  constexpr std::uint16_t kGroup = 7;
  constexpr std::uint32_t kEntries = 8;
  constexpr std::uint32_t kBufSize = 128;

  auto res = ProvidedBufferRing::Create(*ring, kGroup, kEntries, kBufSize);
  TE_CHECK(res.ok());
  auto pbr = std::move(*res);

  TE_CHECK(pbr->is_registered());
  TE_CHECK(pbr->buf_group() == kGroup);
  TE_CHECK(pbr->ring_entries() == kEntries);
  TE_CHECK(pbr->buffer_size() == kBufSize);
  TE_CHECK(pbr->in_use_count() == 0);
  TE_CHECK(pbr->GetBuffer(kEntries) == nullptr);
  TE_CHECK(pbr->GetBuffer(999) == nullptr);
  TE_CHECK(pbr->in_use_count() == 0);

  std::vector<const void*> ptrs;
  for (std::uint32_t i = 0; i < kEntries; ++i) {
    const void* p = pbr->GetBuffer(static_cast<std::uint16_t>(i));
    TE_CHECK(p != nullptr);
    TE_CHECK(reinterpret_cast<std::uintptr_t>(p) % page_size == 0);
    const auto* bytes = static_cast<const std::uint8_t*>(p);
    TE_CHECK(bytes[0] == 0);
    TE_CHECK(bytes[kBufSize - 1] == 0);
    for (const void* prev : ptrs) {
      TE_CHECK(prev != p);
    }
    ptrs.push_back(p);
  }
  TE_CHECK(pbr->in_use_count() == kEntries);

  // Out-of-range recycle must be a harmless no-op.
  pbr->Recycle(kEntries);
  pbr->Recycle(65535);
  const std::uint16_t bad_bids[2] = {kEntries, 65535};
  pbr->RecycleBatch(bad_bids, 2);
  pbr->RecycleBatch(nullptr, 4);
  TE_CHECK(pbr->is_registered());

  TE_CHECK(pbr->Unregister().ok());
  TE_CHECK(!pbr->is_registered());
  TE_CHECK(pbr->GetBuffer(0) == nullptr);
  TE_CHECK(pbr->Unregister().ok());
}

void TestMultiPacketRecvAndRecycle() {
  auto ring = MakeRing();
  SocketPair pair;
  constexpr std::uint16_t kGroup = 3;
  constexpr std::uint32_t kEntries = 8;
  constexpr std::uint32_t kBufSize = 128;

  auto res = ProvidedBufferRing::Create(*ring, kGroup, kEntries, kBufSize);
  TE_CHECK(res.ok());
  auto pbr = std::move(*res);

  std::vector<std::uint32_t> bid_counts(kEntries, 0);
  constexpr std::size_t kPackets = 20;
  for (std::size_t i = 0; i < kPackets; ++i) {
    char payload[64];
    const int len = std::snprintf(payload, sizeof(payload), "packet-%02zu", i);
    TE_CHECK(len > 0);
    SendBytes(pair.a.fd, payload, static_cast<std::size_t>(len));

    Sqe* sqe = ring->GetSqe();
    TE_CHECK(sqe != nullptr);
    PrepRecvProvided(sqe, pair.b.fd, kBufSize, kGroup, 0, 1000 + i);
    const auto cqes = WaitAndReap(*ring, 1);
    const CqeView& cqe = cqes[0];
    TE_CHECK(cqe.user_data() == 1000 + i);
    TE_CHECK(cqe.res() == len);
    TE_CHECK(cqe.HasBuffer());

    const std::uint16_t bid = cqe.BufferId();
    TE_CHECK(bid < kEntries);
    const void* buf = pbr->GetBuffer(bid);
    TE_CHECK(buf != nullptr);
    TE_CHECK(pbr->in_use_count() == 1);
    TE_CHECK(std::memcmp(buf, payload, static_cast<std::size_t>(len)) == 0);

    pbr->Recycle(bid);
    TE_CHECK(pbr->in_use_count() == 0);
    ++bid_counts[bid];
  }

  bool saw_reuse = false;
  for (std::uint32_t count : bid_counts) {
    if (count > 1) {
      saw_reuse = true;
    }
  }
  TE_CHECK(saw_reuse);
}

void TestRecycleBatch() {
  auto ring = MakeRing();
  SocketPair pair;
  constexpr std::uint16_t kGroup = 4;
  constexpr std::uint32_t kEntries = 8;
  constexpr std::uint32_t kBufSize = 64;
  constexpr std::size_t kBatch = 4;

  auto res = ProvidedBufferRing::Create(*ring, kGroup, kEntries, kBufSize);
  TE_CHECK(res.ok());
  auto pbr = std::move(*res);

  std::uint16_t bids[kBatch] = {};
  for (std::size_t i = 0; i < kBatch; ++i) {
    char payload[32];
    const int len = std::snprintf(payload, sizeof(payload), "batch-%zu", i);
    TE_CHECK(len > 0);
    SendBytes(pair.a.fd, payload, static_cast<std::size_t>(len));

    Sqe* sqe = ring->GetSqe();
    TE_CHECK(sqe != nullptr);
    PrepRecvProvided(sqe, pair.b.fd, kBufSize, kGroup, 0, 2000 + i);
    const auto cqes = WaitAndReap(*ring, 1);
    TE_CHECK(cqes[0].user_data() == 2000 + i);
    TE_CHECK(cqes[0].res() == len);
    TE_CHECK(cqes[0].HasBuffer());
    bids[i] = cqes[0].BufferId();
    const void* buf = pbr->GetBuffer(bids[i]);
    TE_CHECK(buf != nullptr);
    TE_CHECK(std::memcmp(buf, payload, static_cast<std::size_t>(len)) == 0);
  }
  TE_CHECK(pbr->in_use_count() == kBatch);

  pbr->RecycleBatch(bids, static_cast<std::uint32_t>(kBatch));
  TE_CHECK(pbr->in_use_count() == 0);

  // Verify the batch-recycled buffers are usable again.
  constexpr char kFollowUp[] = "follow-up";
  SendBytes(pair.a.fd, kFollowUp, sizeof(kFollowUp) - 1);
  Sqe* sqe = ring->GetSqe();
  TE_CHECK(sqe != nullptr);
  PrepRecvProvided(sqe, pair.b.fd, kBufSize, kGroup, 0, 2999);
  const auto cqes = WaitAndReap(*ring, 1);
  TE_CHECK(cqes[0].user_data() == 2999);
  TE_CHECK(cqes[0].res() == static_cast<std::int32_t>(sizeof(kFollowUp) - 1));
  TE_CHECK(cqes[0].HasBuffer());
  const std::uint16_t bid = cqes[0].BufferId();
  const void* buf = pbr->GetBuffer(bid);
  TE_CHECK(buf != nullptr);
  TE_CHECK(std::memcmp(buf, kFollowUp, sizeof(kFollowUp) - 1) == 0);
  pbr->Recycle(bid);
  TE_CHECK(pbr->in_use_count() == 0);
}

void TestExhaustionAndRecovery() {
  auto ring = MakeRing();
  SocketPair pair;
  constexpr std::uint16_t kGroup = 5;
  constexpr std::uint32_t kEntries = 2;
  constexpr std::uint32_t kBufSize = 64;

  auto res = ProvidedBufferRing::Create(*ring, kGroup, kEntries, kBufSize);
  TE_CHECK(res.ok());
  auto pbr = std::move(*res);

  std::vector<std::uint16_t> held_bids;
  for (std::uint32_t i = 0; i < kEntries; ++i) {
    char payload[32];
    const int len = std::snprintf(payload, sizeof(payload), "held-%u", i);
    TE_CHECK(len > 0);
    SendBytes(pair.a.fd, payload, static_cast<std::size_t>(len));

    Sqe* sqe = ring->GetSqe();
    TE_CHECK(sqe != nullptr);
    PrepRecvProvided(sqe, pair.b.fd, kBufSize, kGroup, 0, 3000 + i);
    const auto cqes = WaitAndReap(*ring, 1);
    TE_CHECK(cqes[0].user_data() == 3000 + i);
    TE_CHECK(cqes[0].res() == len);
    TE_CHECK(cqes[0].HasBuffer());
    const std::uint16_t bid = cqes[0].BufferId();
    TE_CHECK(bid < kEntries);
    const void* buf = pbr->GetBuffer(bid);
    TE_CHECK(buf != nullptr);
    TE_CHECK(std::memcmp(buf, payload, static_cast<std::size_t>(len)) == 0);
    held_bids.push_back(bid);
  }
  TE_CHECK(pbr->in_use_count() == kEntries);

  // All buffers are consumed and not recycled: recv must fail with -ENOBUFS.
  constexpr char kAfter[] = "after-exhaust";
  SendBytes(pair.a.fd, kAfter, sizeof(kAfter) - 1);
  Sqe* empty_sqe = ring->GetSqe();
  TE_CHECK(empty_sqe != nullptr);
  PrepRecvProvided(empty_sqe, pair.b.fd, kBufSize, kGroup, 0, 3777);
  const auto enobufs = WaitAndReap(*ring, 1);
  TE_CHECK(enobufs[0].user_data() == 3777);
  TE_CHECK(enobufs[0].res() == -ENOBUFS);
  TE_CHECK(!enobufs[0].HasBuffer());
  TE_CHECK(pbr->in_use_count() == kEntries);

  // Replenish the ring and re-arm recv; queued data must arrive cleanly.
  pbr->RecycleBatch(held_bids.data(),
                    static_cast<std::uint32_t>(held_bids.size()));
  TE_CHECK(pbr->in_use_count() == 0);

  Sqe* rearm_sqe = ring->GetSqe();
  TE_CHECK(rearm_sqe != nullptr);
  PrepRecvProvided(rearm_sqe, pair.b.fd, kBufSize, kGroup, 0, 3778);
  const auto recovered = WaitAndReap(*ring, 1);
  TE_CHECK(recovered[0].user_data() == 3778);
  TE_CHECK(recovered[0].res() == static_cast<std::int32_t>(sizeof(kAfter) - 1));
  TE_CHECK(recovered[0].HasBuffer());
  const std::uint16_t bid = recovered[0].BufferId();
  const void* buf = pbr->GetBuffer(bid);
  TE_CHECK(buf != nullptr);
  TE_CHECK(std::memcmp(buf, kAfter, sizeof(kAfter) - 1) == 0);
  pbr->Recycle(bid);
  TE_CHECK(pbr->in_use_count() == 0);

  // Normal reception continues afterwards.
  constexpr char kNext[] = "next-packet";
  SendBytes(pair.a.fd, kNext, sizeof(kNext) - 1);
  Sqe* next_sqe = ring->GetSqe();
  TE_CHECK(next_sqe != nullptr);
  PrepRecvProvided(next_sqe, pair.b.fd, kBufSize, kGroup, 0, 3779);
  const auto next = WaitAndReap(*ring, 1);
  TE_CHECK(next[0].user_data() == 3779);
  TE_CHECK(next[0].res() == static_cast<std::int32_t>(sizeof(kNext) - 1));
  TE_CHECK(next[0].HasBuffer());
  const std::uint16_t next_bid = next[0].BufferId();
  const void* next_buf = pbr->GetBuffer(next_bid);
  TE_CHECK(next_buf != nullptr);
  TE_CHECK(std::memcmp(next_buf, kNext, sizeof(kNext) - 1) == 0);
  pbr->Recycle(next_bid);
}

void TestMultishotExhaustionAndRecovery() {
  auto ring = MakeRing();
  SocketPair pair;
  constexpr std::uint16_t kGroup = 6;
  constexpr std::uint32_t kEntries = 2;
  constexpr std::uint32_t kBufSize = 64;
  constexpr std::uint64_t kRecvUd = 900;
  constexpr std::uint64_t kRecvUd2 = 901;
  constexpr std::uint64_t kCancelUd = 902;

  auto res = ProvidedBufferRing::Create(*ring, kGroup, kEntries, kBufSize);
  TE_CHECK(res.ok());
  auto pbr = std::move(*res);

  SendBytes(pair.a.fd, "m0", 2);
  Sqe* sqe = ring->GetSqe();
  TE_CHECK(sqe != nullptr);
  PrepRecvMultishotProvided(sqe, pair.b.fd, kBufSize, kGroup, 0, kRecvUd);
  const auto c0 = WaitAndReap(*ring, 1);
  TE_CHECK(c0[0].user_data() == kRecvUd);
  TE_CHECK(c0[0].res() == 2);
  TE_CHECK(c0[0].HasMore());
  TE_CHECK(c0[0].HasBuffer());
  const std::uint16_t bid0 = c0[0].BufferId();
  const void* buf0 = pbr->GetBuffer(bid0);
  TE_CHECK(buf0 != nullptr);
  TE_CHECK(std::memcmp(buf0, "m0", 2) == 0);

  SendBytes(pair.a.fd, "m1", 2);
  const auto c1 = WaitAndReap(*ring, 1);
  TE_CHECK(c1[0].user_data() == kRecvUd);
  TE_CHECK(c1[0].res() == 2);
  TE_CHECK(c1[0].HasMore());
  TE_CHECK(c1[0].HasBuffer());
  const std::uint16_t bid1 = c1[0].BufferId();
  const void* buf1 = pbr->GetBuffer(bid1);
  TE_CHECK(buf1 != nullptr);
  TE_CHECK(std::memcmp(buf1, "m1", 2) == 0);
  TE_CHECK(bid0 != bid1);
  TE_CHECK(pbr->in_use_count() == kEntries);

  // Exhausted group: multishot recv completes with -ENOBUFS and clears MORE.
  SendBytes(pair.a.fd, "m2", 2);
  const auto c2 = WaitAndReap(*ring, 1);
  TE_CHECK(c2[0].user_data() == kRecvUd);
  TE_CHECK(c2[0].res() == -ENOBUFS);
  TE_CHECK(!c2[0].HasMore());
  TE_CHECK(!c2[0].HasBuffer());

  // Recycle and re-arm; the queued "m2" packet must be received.
  const std::uint16_t held[2] = {bid0, bid1};
  pbr->RecycleBatch(held, 2);
  TE_CHECK(pbr->in_use_count() == 0);

  Sqe* arm_sqe = ring->GetSqe();
  TE_CHECK(arm_sqe != nullptr);
  PrepRecvMultishotProvided(arm_sqe, pair.b.fd, kBufSize, kGroup, 0,
                            kRecvUd2);
  const auto c3 = WaitAndReap(*ring, 1);
  TE_CHECK(c3[0].user_data() == kRecvUd2);
  TE_CHECK(c3[0].res() == 2);
  TE_CHECK(c3[0].HasMore());
  TE_CHECK(c3[0].HasBuffer());
  const std::uint16_t bid3 = c3[0].BufferId();
  const void* buf3 = pbr->GetBuffer(bid3);
  TE_CHECK(buf3 != nullptr);
  TE_CHECK(std::memcmp(buf3, "m2", 2) == 0);
  pbr->Recycle(bid3);
  TE_CHECK(pbr->in_use_count() == 0);

  // Cancel the re-armed multishot request and reap its final CQE.
  Sqe* cancel_sqe = ring->GetSqe();
  TE_CHECK(cancel_sqe != nullptr);
  PrepCancel(cancel_sqe, kRecvUd2, ToCancelFlagBits(CancelFlag::kNone),
             kCancelUd);

  bool saw_cancel = false;
  bool saw_final = false;
  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::seconds(5);
  while (!saw_cancel || !saw_final) {
    const auto cqes = WaitAndReap(*ring, 1, RemainingUntil(deadline));
    const CqeView& cqe = cqes[0];
    if (cqe.user_data() == kCancelUd) {
      TE_CHECK(cqe.res() == 0 || IsBenignCancelResult(cqe.res()));
      saw_cancel = true;
    } else if (cqe.user_data() == kRecvUd2) {
      if (cqe.HasMore()) {
        continue;
      }
      TE_CHECK(cqe.res() == -ECANCELED);
      saw_final = true;
    } else {
      TE_CHECK(false);
    }
  }
}

void TestMoveSemantics() {
  auto ring = MakeRing();

  auto r1 = ProvidedBufferRing::Create(*ring, 11, 4, 64);
  TE_CHECK(r1.ok());
  auto p1 = std::move(*r1);

  auto r2 = ProvidedBufferRing::Create(*ring, 12, 4, 64);
  TE_CHECK(r2.ok());
  auto p2 = std::move(*r2);

  auto p3 = std::make_unique<ProvidedBufferRing>(std::move(*p1));
  TE_CHECK(!p1->is_registered());
  TE_CHECK(p1->buf_group() == 0);
  TE_CHECK(p1->ring_entries() == 0);
  TE_CHECK(p3->is_registered());
  TE_CHECK(p3->buf_group() == 11);

  // Move assignment must unregister p2's old group (12).
  *p2 = std::move(*p3);
  TE_CHECK(p3->buf_group() == 0);
  TE_CHECK(!p3->is_registered());
  TE_CHECK(p2->is_registered());
  TE_CHECK(p2->buf_group() == 11);

  // Group 12 was released and can be registered again.
  auto r4 = ProvidedBufferRing::Create(*ring, 12, 4, 64);
  TE_CHECK(r4.ok());

  // Group 11 is still registered, so registering it again must fail.
  auto dup = ProvidedBufferRing::Create(*ring, 11, 4, 64);
  TE_CHECK(!dup.ok());
}

void TestReversedDestructionOrder() {
  // Case 1: Destroy IoUring first, then explicit Unregister().
  {
    auto ring = MakeRing();
    auto res = ProvidedBufferRing::Create(*ring, 1, 4, 64);
    TE_CHECK(res.ok());
    auto pbr = std::move(*res);

    ring.reset();
    TE_CHECK(pbr->Unregister().ok());
    TE_CHECK(!pbr->is_registered());
    TE_CHECK(pbr->Unregister().ok());
  }

  // Case 2: Destroy ring1, create ring2 (potentially reusing the same fd
  // number) with the same buf_group, then destroy pbr1. pbr1 MUST skip
  // IORING_UNREGISTER_PBUF_RING so ring2's buffer group stays intact.
  {
    auto ring1 = MakeRing();
    const int ring1_fd = ring1->ring_fd();
    auto r1 = ProvidedBufferRing::Create(*ring1, 9, 4, 64);
    TE_CHECK(r1.ok());
    auto pbr1 = std::move(*r1);

    ring1.reset();

    auto ring2 = MakeRing();
    auto r2 = ProvidedBufferRing::Create(*ring2, 9, 4, 64);
    TE_CHECK(r2.ok());
    auto pbr2 = std::move(*r2);

    std::printf("reversed destruction: ring1_fd=%d, ring2_fd=%d\n", ring1_fd,
                ring2->ring_fd());

    pbr1.reset();

    SocketPair pair;
    constexpr char kPayload[] = "still-alive";
    SendBytes(pair.a.fd, kPayload, sizeof(kPayload) - 1);
    Sqe* sqe = ring2->GetSqe();
    TE_CHECK(sqe != nullptr);
    PrepRecvProvided(sqe, pair.b.fd, 64, 9, 0, 4100);
    const auto cqes = WaitAndReap(*ring2, 1);
    TE_CHECK(cqes[0].user_data() == 4100);
    TE_CHECK(cqes[0].res() == static_cast<std::int32_t>(sizeof(kPayload) - 1));
    TE_CHECK(cqes[0].HasBuffer());
    const std::uint16_t bid = cqes[0].BufferId();
    const void* buf = pbr2->GetBuffer(bid);
    TE_CHECK(buf != nullptr);
    TE_CHECK(std::memcmp(buf, kPayload, sizeof(kPayload) - 1) == 0);
    pbr2->Recycle(bid);
  }

  // Case 3: Destroy IoUring first and rely on ~ProvidedBufferRing() cleanup.
  {
    auto ring = MakeRing();
    auto res = ProvidedBufferRing::Create(*ring, 2, 4, 64);
    TE_CHECK(res.ok());
    auto pbr = std::move(*res);

    ring.reset();
    pbr.reset();
  }
}

}  // namespace

int main() {
  TestPrepHelpersAndNullSafety();
  TestValidationErrors();

  const bool pbuf_ring_supported = ProbeKernelPbufRingSupport();
  if (!pbuf_ring_supported) {
    std::printf(
        "[SKIP] Host kernel rejected IORING_REGISTER_PBUF_RING (EINVAL); "
        "skipping live pbuf_ring tests\n");
    std::printf("te_io_uring_buffer_ring_test PASSED (live tests skipped)\n");
    return 0;
  }

  TestCreateQueryAndRecycleGuards();
  TestMultiPacketRecvAndRecycle();
  TestRecycleBatch();
  TestExhaustionAndRecovery();
  TestMultishotExhaustionAndRecovery();
  TestMoveSemantics();
  TestReversedDestructionOrder();
  std::printf("te_io_uring_buffer_ring_test PASSED\n");
  return 0;
}
