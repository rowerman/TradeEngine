#include "te/io_uring/ops_control.h"

// Verify public header does not leak <linux/io_uring.h>, IORING_TIMEOUT_*,
// IORING_LINK_TIMEOUT_UPDATE, IORING_ASYNC_CANCEL_*, IORING_OP_*, or IOSQE_*
// macros.
#if defined(LINUX_IO_URING_H) || defined(IORING_TIMEOUT_ABS) ||          \
    defined(IORING_TIMEOUT_BOOTTIME) ||                                  \
    defined(IORING_TIMEOUT_REALTIME) ||                                  \
    defined(IORING_LINK_TIMEOUT_UPDATE) ||                               \
    defined(IORING_TIMEOUT_ETIME_SUCCESS) ||                             \
    defined(IORING_ASYNC_CANCEL_ALL) ||                                  \
    defined(IORING_ASYNC_CANCEL_FD) ||                                   \
    defined(IORING_ASYNC_CANCEL_ANY) ||                                  \
    defined(IORING_ASYNC_CANCEL_FD_FIXED) ||                             \
    defined(IORING_OP_TIMEOUT) || defined(IORING_OP_TIMEOUT_REMOVE) ||   \
    defined(IORING_OP_LINK_TIMEOUT) ||                                   \
    defined(IORING_OP_ASYNC_CANCEL) || defined(IOSQE_IO_LINK)
#error \
    "Public te/io_uring/ops_control.h must not leak <linux/io_uring.h> macros"
#endif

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
#include "te/io_uring/io_ring.h"
#include "te/io_uring/ops_file.h"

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
using te::io_uring::HasCancelFlag;
using te::io_uring::HasTimeoutFlag;
using te::io_uring::IoUring;
using te::io_uring::IsBenignCancelResult;
using te::io_uring::PrepCancel;
using te::io_uring::PrepCancelFd;
using te::io_uring::PrepLinkTimeout;
using te::io_uring::PrepRead;
using te::io_uring::PrepTimeout;
using te::io_uring::PrepTimeoutRemove;
using te::io_uring::RingOptions;
using te::io_uring::Sqe;
using te::io_uring::SqeFlag;
using te::io_uring::TimeoutFlag;
using te::io_uring::Timespec;
using te::io_uring::ToCancelFlagBits;
using te::io_uring::ToSqeFlagBits;
using te::io_uring::ToTimeoutFlagBits;
using te::io_uring::ToTimespec;

struct ScopedPipe {
  int fds[2] = {-1, -1};

  ScopedPipe() { TE_CHECK(::pipe2(fds, 0) == 0); }

  ~ScopedPipe() noexcept {
    if (fds[0] >= 0) {
      ::close(fds[0]);
    }
    if (fds[1] >= 0) {
      ::close(fds[1]);
    }
  }

  ScopedPipe(const ScopedPipe&) = delete;
  ScopedPipe& operator=(const ScopedPipe&) = delete;
};

std::unique_ptr<IoUring> MakeRing(std::uint32_t entries = 64) {
  RingOptions opts;
  opts.entries = entries;
  auto res = IoUring::Create(opts);
  TE_CHECK(res.ok());
  return std::move(*res);
}

std::vector<CqeView> WaitAndReap(IoUring& ring, std::size_t expected,
                                 std::chrono::nanoseconds timeout =
                                     std::chrono::seconds(2)) {
  std::vector<CqeView> all;
  all.reserve(expected);
  CqeView buf[16];
  while (all.size() < expected) {
    const std::size_t need = expected - all.size();
    auto sub = ring.SubmitAndWait(static_cast<std::uint32_t>(need), timeout);
    TE_CHECK(sub.ok());
    const std::size_t n =
        ring.PeekBatchCqe(buf, std::min(need, sizeof(buf) / sizeof(buf[0])));
    TE_CHECK(n > 0);
    all.insert(all.end(), buf, buf + n);
    ring.CqAdvance(n);
  }
  return all;
}

void PoisonSqe(Sqe* sqe) { std::memset(sqe, 0xAA, sizeof(Sqe)); }

void TestTimespecAndFlagHelpers() {
  constexpr Timespec t_zero = ToTimespec(std::chrono::nanoseconds{0});
  static_assert(t_zero.tv_sec == 0 && t_zero.tv_nsec == 0);

  constexpr Timespec t_neg = ToTimespec(std::chrono::milliseconds{-50});
  static_assert(t_neg.tv_sec == 0 && t_neg.tv_nsec == 0);

  constexpr Timespec t_sub = ToTimespec(std::chrono::milliseconds{25});
  static_assert(t_sub.tv_sec == 0 && t_sub.tv_nsec == 25000000LL);

  constexpr Timespec t_multi = ToTimespec(std::chrono::nanoseconds{2000000007LL});
  static_assert(t_multi.tv_sec == 2 && t_multi.tv_nsec == 7LL);

  static_assert(ToTimeoutFlagBits(TimeoutFlag::kNone) == 0U);
  static_assert(ToTimeoutFlagBits(TimeoutFlag::kAbs) == IORING_TIMEOUT_ABS);
  static_assert(ToTimeoutFlagBits(TimeoutFlag::kBootTime) ==
                IORING_TIMEOUT_BOOTTIME);
  static_assert(ToTimeoutFlagBits(TimeoutFlag::kRealTime) ==
                IORING_TIMEOUT_REALTIME);
  static_assert(ToTimeoutFlagBits(TimeoutFlag::kLinkTimeoutUpdate) ==
                IORING_LINK_TIMEOUT_UPDATE);
  static_assert(ToTimeoutFlagBits(TimeoutFlag::kEtimeSuccess) ==
                IORING_TIMEOUT_ETIME_SUCCESS);

  constexpr TimeoutFlag tf = TimeoutFlag::kAbs | TimeoutFlag::kBootTime;
  static_assert(HasTimeoutFlag(tf, TimeoutFlag::kAbs));
  static_assert(HasTimeoutFlag(tf, TimeoutFlag::kBootTime));
  static_assert(!HasTimeoutFlag(tf, TimeoutFlag::kRealTime));
  static_assert(!HasTimeoutFlag(tf, TimeoutFlag::kNone));
  static_assert(ToTimeoutFlagBits(tf & TimeoutFlag::kAbs) ==
                ToTimeoutFlagBits(TimeoutFlag::kAbs));
  static_assert(ToTimeoutFlagBits(tf ^ TimeoutFlag::kAbs) ==
                ToTimeoutFlagBits(TimeoutFlag::kBootTime));

  static_assert(ToCancelFlagBits(CancelFlag::kNone) == 0U);
  static_assert(ToCancelFlagBits(CancelFlag::kAll) == IORING_ASYNC_CANCEL_ALL);
  static_assert(ToCancelFlagBits(CancelFlag::kFd) == IORING_ASYNC_CANCEL_FD);
  static_assert(ToCancelFlagBits(CancelFlag::kAny) == IORING_ASYNC_CANCEL_ANY);
  static_assert(ToCancelFlagBits(CancelFlag::kFdFixed) ==
                IORING_ASYNC_CANCEL_FD_FIXED);

  constexpr CancelFlag cf = CancelFlag::kFd | CancelFlag::kAll;
  static_assert(HasCancelFlag(cf, CancelFlag::kFd));
  static_assert(HasCancelFlag(cf, CancelFlag::kAll));
  static_assert(!HasCancelFlag(cf, CancelFlag::kAny));
  static_assert(!HasCancelFlag(cf, CancelFlag::kFdFixed));
  static_assert(!HasCancelFlag(cf, CancelFlag::kNone));
  static_assert(ToCancelFlagBits(cf & CancelFlag::kAll) ==
                ToCancelFlagBits(CancelFlag::kAll));
  static_assert(ToCancelFlagBits(cf ^ CancelFlag::kAll) ==
                ToCancelFlagBits(CancelFlag::kFd));

  // Verify compound assignment operators at runtime as well.
  TimeoutFlag mutable_tf = TimeoutFlag::kNone;
  mutable_tf |= TimeoutFlag::kAbs | TimeoutFlag::kRealTime;
  mutable_tf &= ~TimeoutFlag::kRealTime;
  TE_CHECK(mutable_tf == TimeoutFlag::kAbs);

  CancelFlag mutable_cf = CancelFlag::kNone;
  mutable_cf |= CancelFlag::kFd | CancelFlag::kFdFixed;
  mutable_cf &= ~CancelFlag::kFd;
  TE_CHECK(mutable_cf == CancelFlag::kFdFixed);
}

void TestSqeEncodingAndNullSafety() {
  using te::io_uring::Opcode;
  using te::io_uring::detail::ToKernelOpcode;

  Timespec ts = ToTimespec(std::chrono::milliseconds{25});

  // nullptr must be safely ignored.
  PrepTimeout(nullptr, &ts, 0, 0, 1);
  PrepTimeoutRemove(nullptr, 42, 0, 2);
  PrepLinkTimeout(nullptr, &ts, 0, 3);
  PrepCancel(nullptr, 42, 0, 4);
  PrepCancelFd(nullptr, 7, 0, 5);

  Sqe sqe;
  Sqe expected;

  // PrepTimeout
  PoisonSqe(&sqe);
  const std::uint32_t timeout_flags =
      ToTimeoutFlagBits(TimeoutFlag::kAbs | TimeoutFlag::kRealTime);
  PrepTimeout(&sqe, &ts, 3, timeout_flags, 0x101ULL);
  std::memset(&expected, 0, sizeof(expected));
  expected.opcode = ToKernelOpcode(Opcode::kTimeout);
  expected.fd = -1;
  expected.addr =
      static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&ts));
  expected.len = 1;
  expected.off = 3;
  expected.timeout_flags = timeout_flags;
  expected.user_data = 0x101ULL;
  TE_CHECK(std::memcmp(&sqe, &expected, sizeof(Sqe)) == 0);

  // PrepTimeoutRemove
  PoisonSqe(&sqe);
  PrepTimeoutRemove(&sqe, 0xCAFEBABE12345678ULL, 0, 0x102ULL);
  std::memset(&expected, 0, sizeof(expected));
  expected.opcode = ToKernelOpcode(Opcode::kTimeoutRemove);
  expected.fd = -1;
  expected.addr = 0xCAFEBABE12345678ULL;
  expected.len = 0;
  expected.off = 0;
  expected.timeout_flags = 0;
  expected.user_data = 0x102ULL;
  TE_CHECK(std::memcmp(&sqe, &expected, sizeof(Sqe)) == 0);

  // PrepLinkTimeout
  PoisonSqe(&sqe);
  const std::uint32_t link_flags = ToTimeoutFlagBits(TimeoutFlag::kBootTime);
  PrepLinkTimeout(&sqe, &ts, link_flags, 0x103ULL);
  std::memset(&expected, 0, sizeof(expected));
  expected.opcode = ToKernelOpcode(Opcode::kLinkTimeout);
  expected.fd = -1;
  expected.addr =
      static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&ts));
  expected.len = 1;
  expected.off = 0;
  expected.timeout_flags = link_flags;
  expected.user_data = 0x103ULL;
  TE_CHECK(std::memcmp(&sqe, &expected, sizeof(Sqe)) == 0);

  // PrepCancel
  PoisonSqe(&sqe);
  const std::uint32_t cancel_flags = ToCancelFlagBits(CancelFlag::kAll);
  PrepCancel(&sqe, 0xDEADBEEF00112233ULL, cancel_flags, 0x104ULL);
  std::memset(&expected, 0, sizeof(expected));
  expected.opcode = ToKernelOpcode(Opcode::kAsyncCancel);
  expected.fd = -1;
  expected.addr = 0xDEADBEEF00112233ULL;
  expected.len = 0;
  expected.off = 0;
  expected.cancel_flags = cancel_flags;
  expected.user_data = 0x104ULL;
  TE_CHECK(std::memcmp(&sqe, &expected, sizeof(Sqe)) == 0);

  // PrepCancelFd must automatically OR CancelFlag::kFd and clear addr.
  PoisonSqe(&sqe);
  PrepCancelFd(&sqe, 9, ToCancelFlagBits(CancelFlag::kAll | CancelFlag::kFdFixed),
               0x105ULL);
  std::memset(&expected, 0, sizeof(expected));
  expected.opcode = ToKernelOpcode(Opcode::kAsyncCancel);
  expected.fd = 9;
  expected.addr = 0;
  expected.len = 0;
  expected.off = 0;
  expected.cancel_flags =
      IORING_ASYNC_CANCEL_ALL | IORING_ASYNC_CANCEL_FD_FIXED |
      IORING_ASYNC_CANCEL_FD;
  expected.user_data = 0x105ULL;
  TE_CHECK(std::memcmp(&sqe, &expected, sizeof(Sqe)) == 0);
}

void TestIsBenignCancelResult() {
  TE_CHECK(IsBenignCancelResult(-ENOENT));
  TE_CHECK(IsBenignCancelResult(-EALREADY));
  TE_CHECK(!IsBenignCancelResult(0));
  TE_CHECK(!IsBenignCancelResult(-ECANCELED));
  TE_CHECK(!IsBenignCancelResult(-EINVAL));
}

void TestPipeReadWithLinkTimeout() {
  ScopedPipe pipe;
  auto ring = MakeRing();

  constexpr std::uint64_t kReadUd = 1001;
  constexpr std::uint64_t kTimeoutUd = 1002;
  constexpr std::uint32_t kBufSize = 256;

  // Heap-allocate buffer and Timespec so ASan immediately detects any UAF.
  auto buf = std::make_unique<std::uint8_t[]>(kBufSize);
  std::memset(buf.get(), 0x5A, kBufSize);
  auto ts = std::make_unique<Timespec>(ToTimespec(std::chrono::milliseconds{25}));

  Sqe* read_sqe = ring->GetSqe();
  TE_CHECK(read_sqe != nullptr);
  PrepRead(read_sqe, pipe.fds[0], buf.get(), kBufSize, 0, kReadUd);
  read_sqe->flags |= ToSqeFlagBits(SqeFlag::kIoLink);

  Sqe* timeout_sqe = ring->GetSqe();
  TE_CHECK(timeout_sqe != nullptr);
  PrepLinkTimeout(timeout_sqe, ts.get(), ToTimeoutFlagBits(TimeoutFlag::kNone),
                  kTimeoutUd);

  bool saw_read = false;
  bool saw_timeout = false;
  std::int32_t read_res = 0;
  std::int32_t timeout_res = 0;

  const auto start = std::chrono::steady_clock::now();
  const auto cqes = WaitAndReap(*ring, 2, std::chrono::seconds(2));
  const auto elapsed = std::chrono::steady_clock::now() - start;

  for (const auto& cqe : cqes) {
    if (cqe.user_data() == kReadUd) {
      saw_read = true;
      read_res = cqe.res();
    } else if (cqe.user_data() == kTimeoutUd) {
      saw_timeout = true;
      timeout_res = cqe.res();
    } else {
      TE_CHECK(false);
    }
  }

  TE_CHECK(saw_read);
  TE_CHECK(saw_timeout);
  TE_CHECK(read_res == -ECANCELED);
  TE_CHECK(timeout_res == -ETIME || timeout_res == -ECANCELED);
  TE_CHECK(elapsed < std::chrono::seconds(1));

  // Buffers remain valid until both CQEs have been reaped.
  buf.reset();
  ts.reset();
}

void TestPipeReadWithActiveCancel() {
  ScopedPipe pipe;
  auto ring = MakeRing();

  constexpr std::uint64_t kReadUd = 2001;
  constexpr std::uint64_t kCancelUd = 2002;
  constexpr std::uint32_t kBufSize = 256;

  auto buf = std::make_unique<std::uint8_t[]>(kBufSize);
  std::memset(buf.get(), 0xA5, kBufSize);

  Sqe* read_sqe = ring->GetSqe();
  TE_CHECK(read_sqe != nullptr);
  PrepRead(read_sqe, pipe.fds[0], buf.get(), kBufSize, 0, kReadUd);
  auto sub_read = ring->Submit();
  TE_CHECK(sub_read.ok() && *sub_read == 1);

  Sqe* cancel_sqe = ring->GetSqe();
  TE_CHECK(cancel_sqe != nullptr);
  PrepCancel(cancel_sqe, kReadUd, ToCancelFlagBits(CancelFlag::kNone),
             kCancelUd);

  bool saw_read = false;
  bool saw_cancel = false;
  std::int32_t read_res = 0;
  std::int32_t cancel_res = 0;

  // Reap iteratively so we explicitly retain `buf` until the original read's
  // own CQE arrives, not merely when the cancel CQE arrives.
  CqeView cqe_buf[4];
  auto sub_cancel = ring->Submit();
  TE_CHECK(sub_cancel.ok() && *sub_cancel == 1);
  while (!saw_read || !saw_cancel) {
    auto wait_res = ring->SubmitAndWait(1, std::chrono::seconds(2));
    TE_CHECK(wait_res.ok());
    const std::size_t n = ring->PeekBatchCqe(cqe_buf, 4);
    TE_CHECK(n > 0);
    for (std::size_t i = 0; i < n; ++i) {
      if (cqe_buf[i].user_data() == kReadUd) {
        saw_read = true;
        read_res = cqe_buf[i].res();
        buf.reset();  // Safe only after the original request's own CQE.
      } else if (cqe_buf[i].user_data() == kCancelUd) {
        saw_cancel = true;
        cancel_res = cqe_buf[i].res();
      } else {
        TE_CHECK(false);
      }
    }
    ring->CqAdvance(n);
  }

  TE_CHECK(read_res == -ECANCELED);
  TE_CHECK(cancel_res == 0 || IsBenignCancelResult(cancel_res));
}

void TestCancelFdAll() {
  ScopedPipe pipe;
  auto ring = MakeRing();

  constexpr std::uint64_t kRead1Ud = 3001;
  constexpr std::uint64_t kRead2Ud = 3002;
  constexpr std::uint64_t kCancelUd = 3003;
  constexpr std::uint32_t kBufSize = 128;

  auto buf1 = std::make_unique<std::uint8_t[]>(kBufSize);
  auto buf2 = std::make_unique<std::uint8_t[]>(kBufSize);
  std::memset(buf1.get(), 0x11, kBufSize);
  std::memset(buf2.get(), 0x22, kBufSize);

  Sqe* r1 = ring->GetSqe();
  TE_CHECK(r1 != nullptr);
  PrepRead(r1, pipe.fds[0], buf1.get(), kBufSize, 0, kRead1Ud);

  Sqe* r2 = ring->GetSqe();
  TE_CHECK(r2 != nullptr);
  PrepRead(r2, pipe.fds[0], buf2.get(), kBufSize, 0, kRead2Ud);

  auto sub_reads = ring->Submit();
  TE_CHECK(sub_reads.ok() && *sub_reads == 2);

  Sqe* cancel_sqe = ring->GetSqe();
  TE_CHECK(cancel_sqe != nullptr);
  PrepCancelFd(cancel_sqe, pipe.fds[0], ToCancelFlagBits(CancelFlag::kAll),
               kCancelUd);

  const auto cqes = WaitAndReap(*ring, 3, std::chrono::seconds(2));

  bool saw_r1 = false;
  bool saw_r2 = false;
  bool saw_cancel = false;
  std::int32_t cancel_res = -1;

  for (const auto& cqe : cqes) {
    if (cqe.user_data() == kRead1Ud) {
      saw_r1 = true;
      TE_CHECK(cqe.res() == -ECANCELED);
    } else if (cqe.user_data() == kRead2Ud) {
      saw_r2 = true;
      TE_CHECK(cqe.res() == -ECANCELED);
    } else if (cqe.user_data() == kCancelUd) {
      saw_cancel = true;
      cancel_res = cqe.res();
    } else {
      TE_CHECK(false);
    }
  }

  TE_CHECK(saw_r1);
  TE_CHECK(saw_r2);
  TE_CHECK(saw_cancel);
  TE_CHECK(cancel_res == 2);

  buf1.reset();
  buf2.reset();
}

void TestBenignCancelRace() {
  auto ring = MakeRing();

  constexpr std::uint64_t kNonexistentUd = 0x9999888877776666ULL;
  constexpr std::uint64_t kCancelUd = 4001;

  Sqe* cancel_sqe = ring->GetSqe();
  TE_CHECK(cancel_sqe != nullptr);
  PrepCancel(cancel_sqe, kNonexistentUd, ToCancelFlagBits(CancelFlag::kNone),
             kCancelUd);

  const auto cqes = WaitAndReap(*ring, 1, std::chrono::seconds(2));
  TE_CHECK(cqes[0].user_data() == kCancelUd);
  TE_CHECK(cqes[0].res() == -ENOENT);
  TE_CHECK(IsBenignCancelResult(cqes[0].res()));
}

void TestTimeoutRemove() {
  auto ring = MakeRing();

  constexpr std::uint64_t kTimeoutUd = 5001;
  constexpr std::uint64_t kRemoveUd = 5002;

  auto ts = std::make_unique<Timespec>(ToTimespec(std::chrono::seconds{5}));

  Sqe* timeout_sqe = ring->GetSqe();
  TE_CHECK(timeout_sqe != nullptr);
  PrepTimeout(timeout_sqe, ts.get(), 0, ToTimeoutFlagBits(TimeoutFlag::kNone),
              kTimeoutUd);
  auto sub_timeout = ring->Submit();
  TE_CHECK(sub_timeout.ok() && *sub_timeout == 1);

  Sqe* remove_sqe = ring->GetSqe();
  TE_CHECK(remove_sqe != nullptr);
  PrepTimeoutRemove(remove_sqe, kTimeoutUd,
                    ToTimeoutFlagBits(TimeoutFlag::kNone), kRemoveUd);

  const auto start = std::chrono::steady_clock::now();
  const auto cqes = WaitAndReap(*ring, 2, std::chrono::seconds(2));
  const auto elapsed = std::chrono::steady_clock::now() - start;

  bool saw_timeout = false;
  bool saw_remove = false;
  for (const auto& cqe : cqes) {
    if (cqe.user_data() == kTimeoutUd) {
      saw_timeout = true;
      TE_CHECK(cqe.res() == -ECANCELED);
    } else if (cqe.user_data() == kRemoveUd) {
      saw_remove = true;
      TE_CHECK(cqe.res() == 0);
    } else {
      TE_CHECK(false);
    }
  }

  TE_CHECK(saw_timeout);
  TE_CHECK(saw_remove);
  TE_CHECK(elapsed < std::chrono::seconds(1));

  ts.reset();
}

}  // namespace

int main() {
  TestTimespecAndFlagHelpers();
  TestSqeEncodingAndNullSafety();
  TestIsBenignCancelResult();
  TestPipeReadWithLinkTimeout();
  TestPipeReadWithActiveCancel();
  TestCancelFdAll();
  TestBenignCancelRace();
  TestTimeoutRemove();
  std::printf("te_io_uring_ops_control_test PASSED\n");
  return 0;
}