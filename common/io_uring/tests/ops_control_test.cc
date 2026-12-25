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
    defined(IORING_OP_ASYNC_CANCEL) || defined(IOSQE_IO_LINK) ||         \
    defined(IORING_OP_MSG_RING) || defined(IORING_MSG_RING_CQE_SKIP) ||  \
    defined(IORING_MSG_RING_FLAGS_PASS)
#error \
    "Public te/io_uring/ops_control.h must not leak <linux/io_uring.h> macros"
#endif

#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <thread>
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
using te::io_uring::HasMsgRingFlag;
using te::io_uring::HasTimeoutFlag;
using te::io_uring::IoUring;
using te::io_uring::IsBenignCancelResult;
using te::io_uring::MsgRingCommand;
using te::io_uring::MsgRingFlag;
using te::io_uring::Opcode;
using te::io_uring::PrepCancel;
using te::io_uring::PrepCancelFd;
using te::io_uring::PrepLinkTimeout;
using te::io_uring::PrepMsgRing;
using te::io_uring::PrepRead;
using te::io_uring::PrepTimeout;
using te::io_uring::PrepTimeoutRemove;
using te::io_uring::RingOptions;
using te::io_uring::Sqe;
using te::io_uring::SqeFlag;
using te::io_uring::TimeoutFlag;
using te::io_uring::Timespec;
using te::io_uring::ToCancelFlagBits;
using te::io_uring::ToMsgRingCommand;
using te::io_uring::ToMsgRingFlagBits;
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

  static_assert(ToMsgRingCommand(MsgRingCommand::kData) == IORING_MSG_DATA);
  static_assert(ToMsgRingCommand(MsgRingCommand::kSendFd) ==
                IORING_MSG_SEND_FD);

  static_assert(ToMsgRingFlagBits(MsgRingFlag::kNone) == 0U);
  static_assert(ToMsgRingFlagBits(MsgRingFlag::kCqeSkip) ==
                IORING_MSG_RING_CQE_SKIP);
  static_assert(ToMsgRingFlagBits(MsgRingFlag::kFlagsPass) ==
                IORING_MSG_RING_FLAGS_PASS);

  constexpr MsgRingFlag mrf = MsgRingFlag::kCqeSkip | MsgRingFlag::kFlagsPass;
  static_assert(HasMsgRingFlag(mrf, MsgRingFlag::kCqeSkip));
  static_assert(HasMsgRingFlag(mrf, MsgRingFlag::kFlagsPass));
  static_assert(!HasMsgRingFlag(mrf, MsgRingFlag::kNone));
  static_assert(!HasMsgRingFlag(MsgRingFlag::kCqeSkip,
                                MsgRingFlag::kFlagsPass));
  static_assert(ToMsgRingFlagBits(mrf & MsgRingFlag::kCqeSkip) ==
                ToMsgRingFlagBits(MsgRingFlag::kCqeSkip));
  static_assert(ToMsgRingFlagBits(mrf ^ MsgRingFlag::kCqeSkip) ==
                ToMsgRingFlagBits(MsgRingFlag::kFlagsPass));

  MsgRingFlag mutable_mrf = MsgRingFlag::kNone;
  mutable_mrf |= MsgRingFlag::kCqeSkip | MsgRingFlag::kFlagsPass;
  mutable_mrf &= ~MsgRingFlag::kCqeSkip;
  TE_CHECK(mutable_mrf == MsgRingFlag::kFlagsPass);
}

void TestSqeEncodingAndNullSafety() {
  using te::io_uring::detail::ToKernelOpcode;

  Timespec ts = ToTimespec(std::chrono::milliseconds{25});

  // nullptr must be safely ignored.
  PrepTimeout(nullptr, &ts, 0, 0, 1);
  PrepTimeoutRemove(nullptr, 42, 0, 2);
  PrepLinkTimeout(nullptr, &ts, 0, 3);
  PrepCancel(nullptr, 42, 0, 4);
  PrepCancelFd(nullptr, 7, 0, 5);
  PrepMsgRing(nullptr, 12, 99, 0xABCDULL, 0, 6);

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

  // PrepMsgRing (IORING_MSG_DATA: len -> target res, off -> target user_data)
  PoisonSqe(&sqe);
  const std::uint32_t msg_ring_flags =
      ToMsgRingFlagBits(MsgRingFlag::kFlagsPass);
  PrepMsgRing(&sqe, 17, 0x12345678U, 0x0102030405060708ULL, msg_ring_flags,
              0x106ULL);
  std::memset(&expected, 0, sizeof(expected));
  expected.opcode = ToKernelOpcode(Opcode::kMsgRing);
  expected.flags = 0;
  expected.ioprio = 0;
  expected.fd = 17;
  expected.addr = ToMsgRingCommand(MsgRingCommand::kData);
  expected.off = 0x0102030405060708ULL;
  expected.len = 0x12345678U;
  expected.msg_ring_flags = msg_ring_flags;
  expected.user_data = 0x106ULL;
  TE_CHECK(std::memcmp(&sqe, &expected, sizeof(Sqe)) == 0);

  // Default flags/user_data must zero-init stale bytes via SqeBuilder.
  PoisonSqe(&sqe);
  PrepMsgRing(&sqe, 33, 7, 0x1122334455667788ULL);
  std::memset(&expected, 0, sizeof(expected));
  expected.opcode = ToKernelOpcode(Opcode::kMsgRing);
  expected.fd = 33;
  expected.addr = ToMsgRingCommand(MsgRingCommand::kData);
  expected.off = 0x1122334455667788ULL;
  expected.len = 7;
  expected.msg_ring_flags = 0;
  expected.user_data = 0;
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

struct MsgRingEndpointConfig {
  int peer_ring_fd = -1;
  std::uint64_t send_res_base = 0;
  std::uint64_t send_target_ud_base = 0;
  std::uint64_t send_ack_ud_base = 0;
  std::uint64_t recv_target_ud_base = 0;
  std::uint64_t recv_res_base = 0;
};

struct MsgRingEndpointResult {
  std::uint32_t received = 0;
  std::uint32_t acked = 0;
};

MsgRingEndpointResult RunMsgRingEndpoint(std::unique_ptr<IoUring> ring,
                                         const MsgRingEndpointConfig& cfg) {
  constexpr std::uint32_t kMessages = 10000;
  constexpr std::uint32_t kBatch = 32;
  constexpr std::uint64_t kTagMask = 0xFFFF000000000000ULL;
  constexpr std::uint64_t kSeqMask = 0x00000000FFFFFFFFULL;

  std::array<std::uint8_t, kMessages> received{};
  std::array<std::uint8_t, kMessages> acked{};
  std::uint32_t received_count = 0;
  std::uint32_t acked_count = 0;

  auto drain_available = [&]() {
    CqeView cqe_buf[64];
    for (;;) {
      const std::size_t n = ring->PeekBatchCqe(cqe_buf, 64);
      if (n == 0) {
        return;
      }
      for (std::size_t i = 0; i < n; ++i) {
        const std::uint64_t ud = cqe_buf[i].user_data();
        const std::uint64_t tag = ud & kTagMask;
        const std::uint32_t seq = static_cast<std::uint32_t>(ud & kSeqMask);
        if (tag == cfg.recv_target_ud_base) {
          TE_CHECK(seq < kMessages);
          TE_CHECK(received[seq] == 0);
          TE_CHECK(cqe_buf[i].res() ==
                   static_cast<std::int32_t>(cfg.recv_res_base | seq));
          received[seq] = 1;
          ++received_count;
        } else if (tag == cfg.send_ack_ud_base) {
          TE_CHECK(seq < kMessages);
          TE_CHECK(acked[seq] == 0);
          TE_CHECK(cqe_buf[i].res() == 0);
          acked[seq] = 1;
          ++acked_count;
        } else {
          TE_CHECK(false);
        }
      }
      ring->CqAdvance(n);
    }
  };

  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(20);

  for (std::uint32_t seq_begin = 0; seq_begin < kMessages;
       seq_begin += kBatch) {
    const std::uint32_t count = std::min(kBatch, kMessages - seq_begin);
    for (std::uint32_t j = 0; j < count; ++j) {
      const std::uint32_t seq = seq_begin + j;
      Sqe* sqe = ring->GetSqe();
      TE_CHECK(sqe != nullptr);
      PrepMsgRing(sqe, cfg.peer_ring_fd,
                  static_cast<std::uint32_t>(cfg.send_res_base | seq),
                  cfg.send_target_ud_base | seq,
                  ToMsgRingFlagBits(MsgRingFlag::kNone),
                  cfg.send_ack_ud_base | seq);
    }
    auto sub = ring->Submit();
    TE_CHECK(sub.ok());
    TE_CHECK(*sub == static_cast<int>(count));

    const std::uint32_t expected_total = seq_begin + count;
    for (;;) {
      drain_available();
      if (received_count >= expected_total && acked_count >= expected_total) {
        break;
      }
      const auto now = std::chrono::steady_clock::now();
      TE_CHECK(now < deadline);
      const auto remaining =
          std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - now);
      TE_CHECK(remaining.count() > 0);
      auto wait = ring->SubmitAndWait(1, remaining);
      TE_CHECK(wait.ok());
    }
  }

  drain_available();
  TE_CHECK(received_count == kMessages);
  TE_CHECK(acked_count == kMessages);
  for (std::uint32_t i = 0; i < kMessages; ++i) {
    TE_CHECK(received[i] == 1);
    TE_CHECK(acked[i] == 1);
  }
  CqeView extra[4];
  TE_CHECK(ring->PeekBatchCqe(extra, 4) == 0);

  return MsgRingEndpointResult{received_count, acked_count};
}

void TestMsgRingCrossRingBidirectional() {
  auto ring_a = MakeRing(128);
  if (!ring_a->SupportsOpcode(Opcode::kMsgRing)) {
    std::printf(
        "[SKIP] IoUring::SupportsOpcode(Opcode::kMsgRing) is false; "
        "skipping live cross-ring MSG_RING test\n");
    return;
  }
  auto ring_b = MakeRing(128);
  if (!ring_b->SupportsOpcode(Opcode::kMsgRing)) {
    std::printf(
        "[SKIP] Second IoUring reports Opcode::kMsgRing unsupported; "
        "skipping live cross-ring MSG_RING test\n");
    return;
  }

  const int fd_a = ring_a->ring_fd();
  const int fd_b = ring_b->ring_fd();

  MsgRingEndpointConfig cfg_a;
  cfg_a.peer_ring_fd = fd_b;
  cfg_a.send_res_base = 0x10000000ULL;
  cfg_a.send_target_ud_base = 0xA000000000000000ULL;
  cfg_a.send_ack_ud_base = 0x5A00000000000000ULL;
  cfg_a.recv_target_ud_base = 0xB000000000000000ULL;
  cfg_a.recv_res_base = 0x20000000ULL;

  MsgRingEndpointConfig cfg_b;
  cfg_b.peer_ring_fd = fd_a;
  cfg_b.send_res_base = 0x20000000ULL;
  cfg_b.send_target_ud_base = 0xB000000000000000ULL;
  cfg_b.send_ack_ud_base = 0x5B00000000000000ULL;
  cfg_b.recv_target_ud_base = 0xA000000000000000ULL;
  cfg_b.recv_res_base = 0x10000000ULL;

  MsgRingEndpointResult res_a;
  MsgRingEndpointResult res_b;
  std::thread thread_a([ring = std::move(ring_a), cfg_a, &res_a]() mutable {
    res_a = RunMsgRingEndpoint(std::move(ring), cfg_a);
  });
  std::thread thread_b([ring = std::move(ring_b), cfg_b, &res_b]() mutable {
    res_b = RunMsgRingEndpoint(std::move(ring), cfg_b);
  });
  thread_a.join();
  thread_b.join();

  TE_CHECK(res_a.received == 10000);
  TE_CHECK(res_a.acked == 10000);
  TE_CHECK(res_b.received == 10000);
  TE_CHECK(res_b.acked == 10000);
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
  TestMsgRingCrossRingBidirectional();
  std::printf("te_io_uring_ops_control_test PASSED\n");
  return 0;
}