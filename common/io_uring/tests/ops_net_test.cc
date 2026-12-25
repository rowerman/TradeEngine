#include "te/io_uring/ops_net.h"

// Verify public header does not leak <linux/io_uring.h>, <poll.h>,
// IORING_* poll/network macros, or POLL* macros.
#if defined(LINUX_IO_URING_H) || defined(POLLIN) || defined(POLLOUT) || \
    defined(POLLERR) || defined(POLLHUP) || defined(POLLRDHUP) ||      \
    defined(POLLPRI) || defined(IORING_OP_POLL_ADD) ||                 \
    defined(IORING_OP_POLL_REMOVE) || defined(IORING_OP_ACCEPT) ||     \
    defined(IORING_OP_CONNECT) || defined(IORING_OP_SEND) ||           \
    defined(IORING_OP_RECV) || defined(IORING_OP_CLOSE) ||             \
    defined(IORING_POLL_ADD_MULTI) || defined(IORING_ACCEPT_MULTISHOT) || \
    defined(IOSQE_IO_LINK)
#error "Public te/io_uring/ops_net.h must not leak kernel/poll macros"
#endif

#include <arpa/inet.h>
#include <dirent.h>
#include <netinet/in.h>
#include <poll.h>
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
#include "te/io_uring/io_ring.h"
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

using te::io_uring::AcceptIoprioFlag;
using te::io_uring::CancelFlag;
using te::io_uring::CqeView;
using te::io_uring::HasPollEvent;
using te::io_uring::IoUring;
using te::io_uring::IsBenignCancelResult;
using te::io_uring::IsDisconnectNetError;
using te::io_uring::IsTransientNetError;
using te::io_uring::kAcceptMultishot;
using te::io_uring::PollAddFlag;
using te::io_uring::PollEvent;
using te::io_uring::PrepAccept;
using te::io_uring::PrepCancel;
using te::io_uring::PrepClose;
using te::io_uring::PrepConnect;
using te::io_uring::PrepMultishotAccept;
using te::io_uring::PrepMultishotPollAdd;
using te::io_uring::PrepPollAdd;
using te::io_uring::PrepPollRemove;
using te::io_uring::PrepRecv;
using te::io_uring::PrepSend;
using te::io_uring::RingOptions;
using te::io_uring::Sqe;
using te::io_uring::ToAcceptIoprioBits;
using te::io_uring::ToCancelFlagBits;
using te::io_uring::ToPollAddFlagBits;
using te::io_uring::ToPollEventBits;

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

  int Release() noexcept {
    const int f = fd;
    fd = -1;
    return f;
  }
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
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (all.size() < expected) {
    const std::size_t need = expected - all.size();
    const auto now = std::chrono::steady_clock::now();
    const auto remaining =
        now < deadline
            ? std::chrono::duration_cast<std::chrono::nanoseconds>(deadline -
                                                                   now)
            : std::chrono::nanoseconds::zero();
    auto sub = ring.SubmitAndWait(static_cast<std::uint32_t>(need), remaining);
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

std::chrono::nanoseconds RemainingUntil(
    std::chrono::steady_clock::time_point deadline) {
  const auto now = std::chrono::steady_clock::now();
  if (now >= deadline) {
    return std::chrono::nanoseconds::zero();
  }
  return std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - now);
}

int CountOpenFds() {
  DIR* dir = ::opendir("/proc/self/fd");
  TE_CHECK(dir != nullptr);
  int count = 0;
  while (const dirent* ent = ::readdir(dir)) {
    if (ent->d_name[0] == '.') {
      continue;
    }
    ++count;
  }
  ::closedir(dir);
  return count;
}

void TestPollEventHelpers() {
  static_assert(ToPollEventBits(PollEvent::kNone) == 0U);
  static_assert(ToPollEventBits(PollEvent::kIn) == POLLIN);
  static_assert(ToPollEventBits(PollEvent::kOut) == POLLOUT);
  static_assert(ToPollEventBits(PollEvent::kErr) == POLLERR);
  static_assert(ToPollEventBits(PollEvent::kHup) == POLLHUP);
#ifdef POLLRDHUP
  static_assert(ToPollEventBits(PollEvent::kRdhup) == POLLRDHUP);
#endif
  static_assert(ToPollEventBits(PollEvent::kPri) == POLLPRI);

  constexpr PollEvent pe = PollEvent::kIn | PollEvent::kRdhup;
  static_assert(HasPollEvent(ToPollEventBits(pe), PollEvent::kIn));
  static_assert(HasPollEvent(pe, PollEvent::kRdhup));
  static_assert(!HasPollEvent(pe, PollEvent::kOut));
  static_assert(!HasPollEvent(pe, PollEvent::kNone));
  static_assert(ToPollEventBits(pe & PollEvent::kIn) ==
                ToPollEventBits(PollEvent::kIn));
  static_assert(ToPollEventBits(pe ^ PollEvent::kIn) ==
                ToPollEventBits(PollEvent::kRdhup));

  PollEvent mutable_pe = PollEvent::kNone;
  mutable_pe |= PollEvent::kIn | PollEvent::kOut;
  mutable_pe &= ~PollEvent::kOut;
  TE_CHECK(mutable_pe == PollEvent::kIn);
}

void TestSqePreparationAndNullSafety() {
  using te::io_uring::Opcode;
  using te::io_uring::detail::ToKernelOpcode;

  sockaddr_storage ss{};
  auto* addr = reinterpret_cast<sockaddr*>(&ss);
  const auto* const_addr = reinterpret_cast<const sockaddr*>(&ss);
  std::uint32_t addrlen = static_cast<std::uint32_t>(sizeof(ss));
  std::uint8_t buf[32] = {};

  // nullptr must be safely ignored.
  PrepAccept(nullptr, 3, addr, &addrlen, 0, 1);
  PrepConnect(nullptr, 3, const_addr, 16, 2);
  PrepSend(nullptr, 3, buf, 8, 0, 3);
  PrepRecv(nullptr, 3, buf, 8, 0, 4);
  PrepClose(nullptr, 3, 5);
  PrepPollAdd(nullptr, 3, ToPollEventBits(PollEvent::kIn), 6);
  PrepPollRemove(nullptr, 42, 7);
  PrepMultishotAccept(nullptr, 3, 0, 8);
  PrepMultishotPollAdd(nullptr, 3, ToPollEventBits(PollEvent::kIn), 9);

  Sqe sqe;
  Sqe expected;

  // PrepAccept
  PoisonSqe(&sqe);
  PrepAccept(&sqe, 5, addr, &addrlen, 0x800U, 0x11ULL);
  std::memset(&expected, 0, sizeof(expected));
  expected.opcode = ToKernelOpcode(Opcode::kAccept);
  expected.fd = 5;
  expected.addr =
      static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(addr));
  expected.off = static_cast<std::uint64_t>(
      reinterpret_cast<std::uintptr_t>(&addrlen));
  expected.len = 0;
  expected.accept_flags = 0x800U;
  expected.user_data = 0x11ULL;
  TE_CHECK(std::memcmp(&sqe, &expected, sizeof(Sqe)) == 0);

  // PrepConnect
  PoisonSqe(&sqe);
  PrepConnect(&sqe, 6, const_addr, 28, 0x12ULL);
  std::memset(&expected, 0, sizeof(expected));
  expected.opcode = ToKernelOpcode(Opcode::kConnect);
  expected.fd = 6;
  expected.addr =
      static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(addr));
  expected.off = 28;
  expected.len = 0;
  expected.user_data = 0x12ULL;
  TE_CHECK(std::memcmp(&sqe, &expected, sizeof(Sqe)) == 0);

  // PrepSend
  PoisonSqe(&sqe);
  PrepSend(&sqe, 7, buf, 16, 0x4000U, 0x13ULL);
  std::memset(&expected, 0, sizeof(expected));
  expected.opcode = ToKernelOpcode(Opcode::kSend);
  expected.fd = 7;
  expected.addr =
      static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(buf));
  expected.len = 16;
  expected.msg_flags = 0x4000U;
  expected.user_data = 0x13ULL;
  TE_CHECK(std::memcmp(&sqe, &expected, sizeof(Sqe)) == 0);

  // PrepRecv
  PoisonSqe(&sqe);
  PrepRecv(&sqe, 8, buf, 24, 0x40U, 0x14ULL);
  std::memset(&expected, 0, sizeof(expected));
  expected.opcode = ToKernelOpcode(Opcode::kRecv);
  expected.fd = 8;
  expected.addr =
      static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(buf));
  expected.len = 24;
  expected.msg_flags = 0x40U;
  expected.user_data = 0x14ULL;
  TE_CHECK(std::memcmp(&sqe, &expected, sizeof(Sqe)) == 0);

  // PrepClose
  PoisonSqe(&sqe);
  PrepClose(&sqe, 9, 0x15ULL);
  std::memset(&expected, 0, sizeof(expected));
  expected.opcode = ToKernelOpcode(Opcode::kClose);
  expected.fd = 9;
  expected.user_data = 0x15ULL;
  TE_CHECK(std::memcmp(&sqe, &expected, sizeof(Sqe)) == 0);

  // PrepPollAdd writes poll32_events and leaves len == 0 (one-shot).
  PoisonSqe(&sqe);
  const std::uint32_t events =
      ToPollEventBits(PollEvent::kIn | PollEvent::kOut | PollEvent::kRdhup);
  PrepPollAdd(&sqe, 10, events, 0x16ULL);
  std::memset(&expected, 0, sizeof(expected));
  expected.opcode = ToKernelOpcode(Opcode::kPollAdd);
  expected.fd = 10;
  expected.len = 0;
  std::uint32_t expected_one_shot_events = events;
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
  expected_one_shot_events =
      (expected_one_shot_events >> 16) | (expected_one_shot_events << 16);
#endif
  expected.poll32_events = expected_one_shot_events;
  expected.user_data = 0x16ULL;
  TE_CHECK(std::memcmp(&sqe, &expected, sizeof(Sqe)) == 0);

  // PrepMultishotAccept: multishot ioprio bit, no addr/addrlen, flags kept.
  static_assert(static_cast<std::uint32_t>(
                    ToAcceptIoprioBits(AcceptIoprioFlag::kMultishot)) ==
                static_cast<std::uint32_t>(IORING_ACCEPT_MULTISHOT));
  static_assert(static_cast<std::uint32_t>(kAcceptMultishot) ==
                static_cast<std::uint32_t>(IORING_ACCEPT_MULTISHOT));
  PoisonSqe(&sqe);
  PrepMultishotAccept(&sqe, 11, 0x80000U, 0x18ULL);
  std::memset(&expected, 0, sizeof(expected));
  expected.opcode = ToKernelOpcode(Opcode::kAccept);
  expected.ioprio = kAcceptMultishot;
  expected.fd = 11;
  expected.addr = 0;
  expected.off = 0;
  expected.len = 0;
  expected.accept_flags = 0x80000U;
  expected.user_data = 0x18ULL;
  TE_CHECK(std::memcmp(&sqe, &expected, sizeof(Sqe)) == 0);

  // PrepMultishotPollAdd: len carries IORING_POLL_ADD_MULTI, events swapped
  // only on big-endian hosts.
  static_assert(ToPollAddFlagBits(PollAddFlag::kMulti) ==
                IORING_POLL_ADD_MULTI);
  PoisonSqe(&sqe);
  const std::uint32_t multi_events =
      ToPollEventBits(PollEvent::kIn | PollEvent::kRdhup);
  PrepMultishotPollAdd(&sqe, 12, multi_events, 0x19ULL);
  std::uint32_t expected_events = multi_events;
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
  expected_events = (expected_events >> 16) | (expected_events << 16);
#endif
  std::memset(&expected, 0, sizeof(expected));
  expected.opcode = ToKernelOpcode(Opcode::kPollAdd);
  expected.fd = 12;
  expected.len = IORING_POLL_ADD_MULTI;
  expected.poll32_events = expected_events;
  expected.user_data = 0x19ULL;
  TE_CHECK(std::memcmp(&sqe, &expected, sizeof(Sqe)) == 0);

  // PrepPollRemove sets addr = target_user_data and fd = -1.
  PoisonSqe(&sqe);
  PrepPollRemove(&sqe, 0xCAFEBABE12345678ULL, 0x17ULL);
  std::memset(&expected, 0, sizeof(expected));
  expected.opcode = ToKernelOpcode(Opcode::kPollRemove);
  expected.fd = -1;
  expected.addr = 0xCAFEBABE12345678ULL;
  expected.len = 0;
  expected.off = 0;
  expected.user_data = 0x17ULL;
  TE_CHECK(std::memcmp(&sqe, &expected, sizeof(Sqe)) == 0);
}

void TestErrorClassification() {
  // Negative CQE res values (kernel errno convention).
  TE_CHECK(IsTransientNetError(-EAGAIN));
  TE_CHECK(IsTransientNetError(-EWOULDBLOCK));
  TE_CHECK(IsTransientNetError(-EINTR));
  TE_CHECK(!IsTransientNetError(0));
  TE_CHECK(!IsTransientNetError(12));
  TE_CHECK(!IsTransientNetError(EAGAIN));
  TE_CHECK(!IsTransientNetError(ECONNRESET));
  TE_CHECK(!IsTransientNetError(INT32_MIN));
  TE_CHECK(!IsTransientNetError(INT32_MAX));
  TE_CHECK(!IsTransientNetError(-ECONNRESET));
  TE_CHECK(!IsTransientNetError(-EPIPE));
  TE_CHECK(!IsTransientNetError(-EINVAL));

  TE_CHECK(IsDisconnectNetError(-ECONNRESET));
  TE_CHECK(IsDisconnectNetError(-EPIPE));
  TE_CHECK(IsDisconnectNetError(-ECONNABORTED));
  TE_CHECK(IsDisconnectNetError(-ENOTCONN));
  TE_CHECK(IsDisconnectNetError(-ESHUTDOWN));
  TE_CHECK(IsDisconnectNetError(-EPROTO));
  TE_CHECK(!IsDisconnectNetError(0));
  TE_CHECK(!IsDisconnectNetError(-EAGAIN));
  TE_CHECK(!IsDisconnectNetError(-EINVAL));
  TE_CHECK(!IsDisconnectNetError(ECONNRESET));
  TE_CHECK(!IsDisconnectNetError(EPIPE));
  TE_CHECK(!IsDisconnectNetError(INT32_MIN));
  TE_CHECK(!IsDisconnectNetError(INT32_MAX));
}

void RecvExact(IoUring& ring, int fd, void* buf, std::size_t len,
               std::uint64_t user_data) {
  auto* out = static_cast<char*>(buf);
  std::size_t got = 0;
  while (got < len) {
    Sqe* recv_sqe = ring.GetSqe();
    TE_CHECK(recv_sqe != nullptr);
    PrepRecv(recv_sqe, fd, out + got, static_cast<std::uint32_t>(len - got), 0,
             user_data);
    const auto cqes = WaitAndReap(ring, 1);
    TE_CHECK(cqes[0].user_data() == user_data);
    TE_CHECK(cqes[0].res() > 0);
    got += static_cast<std::size_t>(cqes[0].res());
  }
}

void TestLiveKernelErrors() {
  auto ring = MakeRing();

  int sv[2] = {-1, -1};
  TE_CHECK(::socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  ScopedFd a(sv[0]);
  ScopedFd b(sv[1]);

  // Idle connected socket with MSG_DONTWAIT -> -EAGAIN.
  {
    constexpr std::uint64_t kRecvUd = 201;
    char recv_buf[16] = {};
    Sqe* recv_sqe = ring->GetSqe();
    TE_CHECK(recv_sqe != nullptr);
    PrepRecv(recv_sqe, a.fd, recv_buf, sizeof(recv_buf), MSG_DONTWAIT, kRecvUd);
    const auto cqes = WaitAndReap(*ring, 1);
    TE_CHECK(cqes[0].user_data() == kRecvUd);
    TE_CHECK(cqes[0].res() == -EAGAIN);
    TE_CHECK(IsTransientNetError(cqes[0].res()));
  }

  // Peer closes; Send with MSG_NOSIGNAL -> -EPIPE.
  b.Reset();
  {
    constexpr std::uint64_t kSendUd = 202;
    constexpr char kMsg[] = "x";
    Sqe* send_sqe = ring->GetSqe();
    TE_CHECK(send_sqe != nullptr);
    PrepSend(send_sqe, a.fd, kMsg, sizeof(kMsg) - 1, MSG_NOSIGNAL, kSendUd);
    const auto cqes = WaitAndReap(*ring, 1);
    TE_CHECK(cqes[0].user_data() == kSendUd);
    TE_CHECK(cqes[0].res() == -EPIPE);
    TE_CHECK(IsDisconnectNetError(cqes[0].res()));
  }
}

void TestLoopbackTcpFlow() {
  auto ring = MakeRing();

  ScopedFd listen_fd(::socket(AF_INET, SOCK_STREAM, 0));
  TE_CHECK(listen_fd.fd >= 0);
  int one = 1;
  TE_CHECK(::setsockopt(listen_fd.fd, SOL_SOCKET, SO_REUSEADDR, &one,
                        sizeof(one)) == 0);

  sockaddr_in bind_addr{};
  bind_addr.sin_family = AF_INET;
  bind_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  bind_addr.sin_port = 0;
  TE_CHECK(::bind(listen_fd.fd, reinterpret_cast<sockaddr*>(&bind_addr),
                  sizeof(bind_addr)) == 0);
  TE_CHECK(::listen(listen_fd.fd, 8) == 0);

  sockaddr_in server_addr{};
  socklen_t server_len = sizeof(server_addr);
  TE_CHECK(::getsockname(listen_fd.fd, reinterpret_cast<sockaddr*>(&server_addr),
                         &server_len) == 0);

  ScopedFd client_fd(::socket(AF_INET, SOCK_STREAM, 0));
  TE_CHECK(client_fd.fd >= 0);

  sockaddr_storage peer_addr{};
  std::uint32_t peer_len = static_cast<std::uint32_t>(sizeof(peer_addr));

  constexpr std::uint64_t kConnectUd = 101;
  constexpr std::uint64_t kAcceptUd = 102;
  constexpr std::uint64_t kPollOutUd = 103;
  constexpr std::uint64_t kPollInUd = 104;
  constexpr std::uint64_t kSendUd = 105;
  constexpr std::uint64_t kRecvUd = 106;
  constexpr std::uint64_t kPendingPollUd = 107;
  constexpr std::uint64_t kPollRemoveUd = 108;
  constexpr std::uint64_t kEofRecvUd = 109;
  constexpr std::uint64_t kCloseUd = 110;

  // Connect + concurrent Accept on loopback.
  Sqe* connect_sqe = ring->GetSqe();
  TE_CHECK(connect_sqe != nullptr);
  PrepConnect(connect_sqe, client_fd.fd,
              reinterpret_cast<const sockaddr*>(&server_addr),
              static_cast<std::uint32_t>(sizeof(server_addr)), kConnectUd);

  Sqe* accept_sqe = ring->GetSqe();
  TE_CHECK(accept_sqe != nullptr);
  PrepAccept(accept_sqe, listen_fd.fd,
             reinterpret_cast<sockaddr*>(&peer_addr), &peer_len, 0, kAcceptUd);

  bool saw_connect = false;
  bool saw_accept = false;
  std::int32_t connect_res = 0;
  std::int32_t accept_res = 0;
  for (const auto& cqe : WaitAndReap(*ring, 2)) {
    if (cqe.user_data() == kConnectUd) {
      saw_connect = true;
      connect_res = cqe.res();
    } else if (cqe.user_data() == kAcceptUd) {
      saw_accept = true;
      accept_res = cqe.res();
    } else {
      TE_CHECK(false);
    }
  }
  TE_CHECK(saw_connect);
  TE_CHECK(saw_accept);
  TE_CHECK(connect_res == 0 || connect_res == -EINPROGRESS);
  TE_CHECK(accept_res >= 0);
  TE_CHECK(peer_len > 0);
  TE_CHECK(peer_addr.ss_family == AF_INET);

  ScopedFd accepted_fd(accept_res);

  // If connect is still in progress, wait for writability via POLLOUT.
  if (connect_res == -EINPROGRESS) {
    Sqe* poll_sqe = ring->GetSqe();
    TE_CHECK(poll_sqe != nullptr);
    PrepPollAdd(poll_sqe, client_fd.fd, ToPollEventBits(PollEvent::kOut),
                kPollOutUd);
    const auto cqes = WaitAndReap(*ring, 1);
    TE_CHECK(cqes[0].user_data() == kPollOutUd);
    TE_CHECK(cqes[0].res() > 0);
    TE_CHECK((static_cast<std::uint32_t>(cqes[0].res()) & POLLOUT) != 0);
    int so_error = 0;
    socklen_t so_len = sizeof(so_error);
    TE_CHECK(::getsockopt(client_fd.fd, SOL_SOCKET, SO_ERROR, &so_error,
                          &so_len) == 0);
    TE_CHECK(so_error == 0);
  }

  // PollAdd(POLLOUT) on the accepted socket is immediately ready.
  {
    Sqe* poll_sqe = ring->GetSqe();
    TE_CHECK(poll_sqe != nullptr);
    PrepPollAdd(poll_sqe, accepted_fd.fd, ToPollEventBits(PollEvent::kOut),
                kPollOutUd);
    const auto cqes = WaitAndReap(*ring, 1);
    TE_CHECK(cqes[0].user_data() == kPollOutUd);
    TE_CHECK(cqes[0].res() > 0);
    TE_CHECK((static_cast<std::uint32_t>(cqes[0].res()) & POLLOUT) != 0);
  }

  // PollAdd(POLLIN) blocks until the client sends data; then Recv consumes it.
  {
    constexpr char kPing[] = "ping";
    Sqe* poll_sqe = ring->GetSqe();
    TE_CHECK(poll_sqe != nullptr);
    PrepPollAdd(poll_sqe, accepted_fd.fd, ToPollEventBits(PollEvent::kIn),
                kPollInUd);

    Sqe* send_sqe = ring->GetSqe();
    TE_CHECK(send_sqe != nullptr);
    PrepSend(send_sqe, client_fd.fd, kPing, sizeof(kPing) - 1, MSG_NOSIGNAL,
             kSendUd);

    bool saw_poll = false;
    bool saw_send = false;
    for (const auto& cqe : WaitAndReap(*ring, 2)) {
      if (cqe.user_data() == kPollInUd) {
        saw_poll = true;
        TE_CHECK(cqe.res() > 0);
        TE_CHECK((static_cast<std::uint32_t>(cqe.res()) & POLLIN) != 0);
      } else if (cqe.user_data() == kSendUd) {
        saw_send = true;
        TE_CHECK(cqe.res() == static_cast<std::int32_t>(sizeof(kPing) - 1));
      } else {
        TE_CHECK(false);
      }
    }
    TE_CHECK(saw_poll);
    TE_CHECK(saw_send);

    char recv_buf[16] = {};
    RecvExact(*ring, accepted_fd.fd, recv_buf, sizeof(kPing) - 1, kRecvUd);
    TE_CHECK(std::memcmp(recv_buf, kPing, sizeof(kPing) - 1) == 0);
  }

  // Send from accepted -> Recv on client.
  {
    constexpr char kPong[] = "pong-payload";
    Sqe* send_sqe = ring->GetSqe();
    TE_CHECK(send_sqe != nullptr);
    PrepSend(send_sqe, accepted_fd.fd, kPong, sizeof(kPong) - 1,
             MSG_NOSIGNAL, kSendUd);
    const auto send_cqes = WaitAndReap(*ring, 1);
    TE_CHECK(send_cqes[0].user_data() == kSendUd);
    TE_CHECK(send_cqes[0].res() ==
             static_cast<std::int32_t>(sizeof(kPong) - 1));

    char recv_buf[32] = {};
    RecvExact(*ring, client_fd.fd, recv_buf, sizeof(kPong) - 1, kRecvUd);
    TE_CHECK(std::memcmp(recv_buf, kPong, sizeof(kPong) - 1) == 0);
  }

  // PollRemove cancels a pending PollAdd on an idle socket.
  {
    Sqe* poll_sqe = ring->GetSqe();
    TE_CHECK(poll_sqe != nullptr);
    PrepPollAdd(poll_sqe, accepted_fd.fd, ToPollEventBits(PollEvent::kIn),
                kPendingPollUd);
    auto sub = ring->Submit();
    TE_CHECK(sub.ok() && *sub == 1);

    Sqe* remove_sqe = ring->GetSqe();
    TE_CHECK(remove_sqe != nullptr);
    PrepPollRemove(remove_sqe, kPendingPollUd, kPollRemoveUd);

    bool saw_poll = false;
    bool saw_remove = false;
    for (const auto& cqe : WaitAndReap(*ring, 2)) {
      if (cqe.user_data() == kPendingPollUd) {
        saw_poll = true;
        TE_CHECK(cqe.res() == -ECANCELED);
      } else if (cqe.user_data() == kPollRemoveUd) {
        saw_remove = true;
        TE_CHECK(cqe.res() == 0);
      } else {
        TE_CHECK(false);
      }
    }
    TE_CHECK(saw_poll);
    TE_CHECK(saw_remove);
  }

  // Half-close: shutdown(client, SHUT_WR) makes Recv observe EOF (res == 0).
  {
    TE_CHECK(::shutdown(client_fd.fd, SHUT_WR) == 0);
    char recv_buf[16] = {};
    Sqe* recv_sqe = ring->GetSqe();
    TE_CHECK(recv_sqe != nullptr);
    PrepRecv(recv_sqe, accepted_fd.fd, recv_buf, sizeof(recv_buf), 0,
             kEofRecvUd);
    const auto cqes = WaitAndReap(*ring, 1);
    TE_CHECK(cqes[0].user_data() == kEofRecvUd);
    TE_CHECK(cqes[0].res() == 0);
  }

  // PrepClose closes the regular accepted fd; release RAII ownership first.
  {
    const int fd_to_close = accepted_fd.Release();
    Sqe* close_sqe = ring->GetSqe();
    TE_CHECK(close_sqe != nullptr);
    PrepClose(close_sqe, fd_to_close, kCloseUd);
    const auto cqes = WaitAndReap(*ring, 1);
    TE_CHECK(cqes[0].user_data() == kCloseUd);
    TE_CHECK(cqes[0].res() == 0);
  }
}

void TestLiveMultishotAccept() {
  auto ring = MakeRing();
  const int baseline_fds = CountOpenFds();

  ScopedFd listen_fd(::socket(AF_INET, SOCK_STREAM, 0));
  TE_CHECK(listen_fd.fd >= 0);
  int one = 1;
  TE_CHECK(::setsockopt(listen_fd.fd, SOL_SOCKET, SO_REUSEADDR, &one,
                        sizeof(one)) == 0);

  sockaddr_in bind_addr{};
  bind_addr.sin_family = AF_INET;
  bind_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  bind_addr.sin_port = 0;
  TE_CHECK(::bind(listen_fd.fd, reinterpret_cast<sockaddr*>(&bind_addr),
                  sizeof(bind_addr)) == 0);
  TE_CHECK(::listen(listen_fd.fd, 128) == 0);

  sockaddr_in server_addr{};
  socklen_t server_len = sizeof(server_addr);
  TE_CHECK(::getsockname(listen_fd.fd, reinterpret_cast<sockaddr*>(&server_addr),
                         &server_len) == 0);

  constexpr std::uint64_t kAcceptUd = 301;
  constexpr std::uint64_t kCancelUd = 302;
  constexpr std::size_t kConnections = 64;

  {
    Sqe* accept_sqe = ring->GetSqe();
    TE_CHECK(accept_sqe != nullptr);
    PrepMultishotAccept(accept_sqe, listen_fd.fd, 0, kAcceptUd);
    auto sub = ring->Submit();
    TE_CHECK(sub.ok() && *sub == 1);
  }

  std::vector<int> accepted;
  accepted.reserve(kConnections);
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(5);

  for (std::size_t i = 0; i < kConnections; ++i) {
    ScopedFd client(::socket(AF_INET, SOCK_STREAM, 0));
    TE_CHECK(client.fd >= 0);
    TE_CHECK(::connect(client.fd,
                       reinterpret_cast<const sockaddr*>(&server_addr),
                       sizeof(server_addr)) == 0);

    int accepted_fd = -1;
    while (accepted_fd < 0) {
      const auto cqes = WaitAndReap(*ring, 1, RemainingUntil(deadline));
      TE_CHECK(cqes[0].user_data() == kAcceptUd);
      TE_CHECK(cqes[0].HasMore());
      if (cqes[0].res() == -EAGAIN) {
        continue;
      }
      TE_CHECK(cqes[0].res() >= 0);
      accepted_fd = cqes[0].res();
    }
    accepted.push_back(accepted_fd);
  }

  TE_CHECK(accepted.size() == kConnections);
  for (int fd : accepted) {
    int type = 0;
    socklen_t type_len = sizeof(type);
    TE_CHECK(::getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &type_len) == 0);
    TE_CHECK(type == SOCK_STREAM);
  }
  {
    std::vector<int> sorted = accepted;
    std::sort(sorted.begin(), sorted.end());
    TE_CHECK(std::unique(sorted.begin(), sorted.end()) == sorted.end());
  }

  Sqe* cancel_sqe = ring->GetSqe();
  TE_CHECK(cancel_sqe != nullptr);
  PrepCancel(cancel_sqe, kAcceptUd, ToCancelFlagBits(CancelFlag::kNone),
             kCancelUd);

  bool saw_cancel = false;
  bool saw_final_accept = false;
  const auto cancel_deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (!saw_cancel || !saw_final_accept) {
    const auto cqes = WaitAndReap(*ring, 1, RemainingUntil(cancel_deadline));
    const CqeView& cqe = cqes[0];
    if (cqe.user_data() == kCancelUd) {
      TE_CHECK(cqe.res() == 0 || IsBenignCancelResult(cqe.res()));
      saw_cancel = true;
    } else if (cqe.user_data() == kAcceptUd) {
      if (cqe.HasMore()) {
        if (cqe.res() >= 0) {
          accepted.push_back(cqe.res());
        }
        continue;
      }
      TE_CHECK(cqe.res() == -ECANCELED);
      saw_final_accept = true;
    } else {
      TE_CHECK(false);
    }
  }

  for (int fd : accepted) {
    TE_CHECK(::close(fd) == 0);
  }
  accepted.clear();
  listen_fd.Reset();
  TE_CHECK(CountOpenFds() == baseline_fds);
}

void TestLiveMultishotPoll() {
  auto ring = MakeRing();

  int fds[2] = {-1, -1};
  TE_CHECK(::pipe(fds) == 0);
  ScopedFd read_end(fds[0]);
  ScopedFd write_end(fds[1]);

  constexpr std::uint64_t kPollUd = 401;
  constexpr std::uint64_t kRemoveUd = 402;
  constexpr std::size_t kEvents = 4;

  {
    Sqe* poll_sqe = ring->GetSqe();
    TE_CHECK(poll_sqe != nullptr);
    PrepMultishotPollAdd(poll_sqe, read_end.fd, ToPollEventBits(PollEvent::kIn),
                         kPollUd);
    auto sub = ring->Submit();
    TE_CHECK(sub.ok() && *sub == 1);
  }

  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(5);
  for (std::size_t i = 0; i < kEvents; ++i) {
    const char byte = static_cast<char>('a' + i);
    TE_CHECK(::write(write_end.fd, &byte, 1) == 1);
    const auto cqes = WaitAndReap(*ring, 1, RemainingUntil(deadline));
    TE_CHECK(cqes[0].user_data() == kPollUd);
    TE_CHECK(cqes[0].res() > 0);
    TE_CHECK((static_cast<std::uint32_t>(cqes[0].res()) & POLLIN) != 0);
    TE_CHECK(cqes[0].HasMore());
    char drained = 0;
    TE_CHECK(::read(read_end.fd, &drained, 1) == 1);
    TE_CHECK(drained == byte);
  }

  Sqe* remove_sqe = ring->GetSqe();
  TE_CHECK(remove_sqe != nullptr);
  PrepPollRemove(remove_sqe, kPollUd, kRemoveUd);

  bool saw_remove = false;
  bool saw_final_poll = false;
  const auto cancel_deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (!saw_remove || !saw_final_poll) {
    const auto cqes = WaitAndReap(*ring, 1, RemainingUntil(cancel_deadline));
    const CqeView& cqe = cqes[0];
    if (cqe.user_data() == kRemoveUd) {
      TE_CHECK(cqe.res() == 0 || IsBenignCancelResult(cqe.res()));
      saw_remove = true;
    } else if (cqe.user_data() == kPollUd) {
      if (cqe.HasMore()) {
        continue;
      }
      TE_CHECK(cqe.res() == -ECANCELED);
      saw_final_poll = true;
    } else {
      TE_CHECK(false);
    }
  }
}

}  // namespace

int main() {
  TestPollEventHelpers();
  TestSqePreparationAndNullSafety();
  TestErrorClassification();
  TestLoopbackTcpFlow();
  TestLiveKernelErrors();
  TestLiveMultishotAccept();
  TestLiveMultishotPoll();
  std::printf("te_io_uring_ops_net_test PASSED\n");
  return 0;
}
