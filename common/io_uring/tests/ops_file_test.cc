#include "te/io_uring/ops_file.h"

// Verify public header does not leak <linux/io_uring.h>, IORING_FSYNC_*,
// IORING_OP_*, or IOSQE_* macros.
#if defined(LINUX_IO_URING_H) || defined(IORING_FSYNC_DATASYNC) || \
    defined(IORING_OP_READ) || defined(IORING_OP_WRITE) ||         \
    defined(IORING_OP_READV) || defined(IORING_OP_WRITEV) ||       \
    defined(IORING_OP_FSYNC) || defined(IOSQE_IO_LINK) ||          \
    defined(IOSQE_FIXED_FILE)
#error "Public te/io_uring/ops_file.h must not leak <linux/io_uring.h> macros"
#endif

#include <fcntl.h>
#include <sys/uio.h>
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
using te::io_uring::FsyncFlag;
using te::io_uring::IoUring;
using te::io_uring::PrepFdatasync;
using te::io_uring::PrepFsync;
using te::io_uring::PrepNop;
using te::io_uring::PrepRead;
using te::io_uring::PrepReadv;
using te::io_uring::PrepWrite;
using te::io_uring::PrepWritev;
using te::io_uring::RingOptions;
using te::io_uring::Sqe;
using te::io_uring::SqeFlag;
using te::io_uring::ToFsyncFlagBits;
using te::io_uring::ToSqeFlagBits;
using te::io_uring::kCurrentFileOffset;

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

struct ScopedTempFile {
  int fd = -1;

  ScopedTempFile() {
    char tmpl[] = "/tmp/te_io_uring_ops_file_XXXXXX";
    fd = ::mkstemp(tmpl);
    TE_CHECK(fd >= 0);
    // Unlink immediately so the temp file is cleaned up even on abort.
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

struct ScopedPipe {
  int fds[2] = {-1, -1};

  explicit ScopedPipe(int flags = 0) {
    TE_CHECK(::pipe2(fds, flags) == 0);
  }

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

std::vector<std::uint8_t> MakePattern(std::size_t len, std::uint8_t seed) {
  std::vector<std::uint8_t> data(len);
  for (std::size_t i = 0; i < len; ++i) {
    data[i] = static_cast<std::uint8_t>((i * 37U + seed * 13U) & 0xFFU);
  }
  return data;
}

void PoisonSqe(Sqe* sqe) { std::memset(sqe, 0xAA, sizeof(Sqe)); }

void TestSqeEncodingAndNullSafety() {
  using te::io_uring::Opcode;
  using te::io_uring::detail::ToKernelOpcode;

  static_assert(kCurrentFileOffset == static_cast<std::uint64_t>(-1));
  static_assert(ToFsyncFlagBits(FsyncFlag::kDatasync) == IORING_FSYNC_DATASYNC);

  // nullptr must be safely ignored.
  std::uint8_t dummy = 0;
  struct iovec iov{&dummy, 1};
  PrepRead(nullptr, 3, &dummy, 1, 0, 1);
  PrepWrite(nullptr, 3, &dummy, 1, 0, 2);
  PrepReadv(nullptr, 3, &iov, 1, 0, 3);
  PrepWritev(nullptr, 3, &iov, 1, 0, 4);
  PrepFsync(nullptr, 3, 0, 5);
  PrepFdatasync(nullptr, 3, 6);

  Sqe sqe;
  Sqe expected;

  PoisonSqe(&sqe);
  PrepRead(&sqe, 7, &dummy, 64, 4096, 0x11ULL);
  std::memset(&expected, 0, sizeof(expected));
  expected.opcode = ToKernelOpcode(Opcode::kRead);
  expected.fd = 7;
  expected.addr =
      static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&dummy));
  expected.len = 64;
  expected.off = 4096;
  expected.user_data = 0x11ULL;
  TE_CHECK(std::memcmp(&sqe, &expected, sizeof(Sqe)) == 0);

  PoisonSqe(&sqe);
  PrepWrite(&sqe, 8, &dummy, 128, kCurrentFileOffset, 0x22ULL);
  std::memset(&expected, 0, sizeof(expected));
  expected.opcode = ToKernelOpcode(Opcode::kWrite);
  expected.fd = 8;
  expected.addr =
      static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&dummy));
  expected.len = 128;
  expected.off = kCurrentFileOffset;
  expected.user_data = 0x22ULL;
  TE_CHECK(std::memcmp(&sqe, &expected, sizeof(Sqe)) == 0);

  PoisonSqe(&sqe);
  PrepReadv(&sqe, 9, &iov, 1, 16, 0x33ULL);
  std::memset(&expected, 0, sizeof(expected));
  expected.opcode = ToKernelOpcode(Opcode::kReadv);
  expected.fd = 9;
  expected.addr =
      static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&iov));
  expected.len = 1;
  expected.off = 16;
  expected.user_data = 0x33ULL;
  TE_CHECK(std::memcmp(&sqe, &expected, sizeof(Sqe)) == 0);

  PoisonSqe(&sqe);
  PrepWritev(&sqe, 10, &iov, 1, 32, 0x44ULL);
  std::memset(&expected, 0, sizeof(expected));
  expected.opcode = ToKernelOpcode(Opcode::kWritev);
  expected.fd = 10;
  expected.addr =
      static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&iov));
  expected.len = 1;
  expected.off = 32;
  expected.user_data = 0x44ULL;
  TE_CHECK(std::memcmp(&sqe, &expected, sizeof(Sqe)) == 0);

  PoisonSqe(&sqe);
  PrepFsync(&sqe, 11, ToFsyncFlagBits(FsyncFlag::kNone), 0x55ULL);
  std::memset(&expected, 0, sizeof(expected));
  expected.opcode = ToKernelOpcode(Opcode::kFsync);
  expected.fd = 11;
  expected.fsync_flags = 0;
  expected.user_data = 0x55ULL;
  TE_CHECK(std::memcmp(&sqe, &expected, sizeof(Sqe)) == 0);

  PoisonSqe(&sqe);
  PrepFdatasync(&sqe, 12, 0x66ULL);
  std::memset(&expected, 0, sizeof(expected));
  expected.opcode = ToKernelOpcode(Opcode::kFsync);
  expected.fd = 12;
  expected.fsync_flags = IORING_FSYNC_DATASYNC;
  expected.user_data = 0x66ULL;
  TE_CHECK(std::memcmp(&sqe, &expected, sizeof(Sqe)) == 0);
}

void TestWriteLinkedFdatasyncAndRandomRead() {
  ScopedTempFile file;
  auto ring = MakeRing();

  struct Chunk {
    std::uint64_t offset;
    std::vector<std::uint8_t> data;
    std::uint64_t ud;
  };
  const std::array<Chunk, 4> chunks = {{
      {4096, MakePattern(512, 1), 101},
      {0, MakePattern(1024, 2), 102},
      {2048, MakePattern(777, 3), 103},
      {8192, MakePattern(2048, 4), 104},
  }};

  // Link all writes into a single chain ending with PrepFdatasync.
  for (std::size_t i = 0; i < chunks.size(); ++i) {
    Sqe* sqe = ring->GetSqe();
    TE_CHECK(sqe != nullptr);
    PrepWrite(sqe, file.fd, chunks[i].data.data(),
              static_cast<std::uint32_t>(chunks[i].data.size()),
              chunks[i].offset, chunks[i].ud);
    sqe->flags |= ToSqeFlagBits(SqeFlag::kIoLink);
  }
  {
    Sqe* sqe = ring->GetSqe();
    TE_CHECK(sqe != nullptr);
    PrepFdatasync(sqe, file.fd, 199);
  }

  auto write_cqes = WaitAndReap(*ring, chunks.size() + 1);
  for (std::size_t i = 0; i < chunks.size(); ++i) {
    TE_CHECK(write_cqes[i].user_data() == chunks[i].ud);
    TE_CHECK(write_cqes[i].res() == static_cast<std::int32_t>(chunks[i].data.size()));
  }
  TE_CHECK(write_cqes.back().user_data() == 199);
  TE_CHECK(write_cqes.back().res() == 0);

  // Random-order offset reads back and byte-for-byte verification.
  const std::array<std::size_t, 4> order = {2, 0, 3, 1};
  std::vector<std::vector<std::uint8_t>> read_bufs(chunks.size());
  for (std::size_t k = 0; k < order.size(); ++k) {
    const std::size_t idx = order[k];
    read_bufs[idx].assign(chunks[idx].data.size(), 0xEE);
    Sqe* sqe = ring->GetSqe();
    TE_CHECK(sqe != nullptr);
    PrepRead(sqe, file.fd, read_bufs[idx].data(),
             static_cast<std::uint32_t>(read_bufs[idx].size()),
             chunks[idx].offset, 200 + idx);
  }

  auto read_cqes = WaitAndReap(*ring, order.size());
  for (const auto& cqe : read_cqes) {
    TE_CHECK(cqe.user_data() >= 200 && cqe.user_data() < 200 + chunks.size());
    const std::size_t idx = static_cast<std::size_t>(cqe.user_data() - 200);
    TE_CHECK(cqe.res() == static_cast<std::int32_t>(chunks[idx].data.size()));
    TE_CHECK(read_bufs[idx] == chunks[idx].data);
  }
}

void TestWritevFsyncReadvRoundTrip() {
  ScopedTempFile file;
  auto ring = MakeRing();

  auto p0 = MakePattern(123, 10);
  auto p1 = MakePattern(1024, 11);
  auto p2 = MakePattern(17, 12);
  auto p3 = MakePattern(500, 13);

  std::vector<std::uint8_t> combined;
  for (const auto* part : {&p0, &p1, &p2, &p3}) {
    combined.insert(combined.end(), part->begin(), part->end());
  }

  const std::array<struct iovec, 4> write_iovs = {{
      {p0.data(), p0.size()},
      {p1.data(), p1.size()},
      {p2.data(), p2.size()},
      {p3.data(), p3.size()},
  }};

  const std::uint64_t kOffset = 512;
  {
    Sqe* sqe = ring->GetSqe();
    TE_CHECK(sqe != nullptr);
    PrepWritev(sqe, file.fd, write_iovs.data(),
               static_cast<std::uint32_t>(write_iovs.size()), kOffset, 301);
    sqe->flags |= ToSqeFlagBits(SqeFlag::kIoLink);
  }
  {
    Sqe* sqe = ring->GetSqe();
    TE_CHECK(sqe != nullptr);
    PrepFsync(sqe, file.fd, ToFsyncFlagBits(FsyncFlag::kNone), 302);
  }

  auto write_cqes = WaitAndReap(*ring, 2);
  TE_CHECK(write_cqes[0].user_data() == 301);
  TE_CHECK(write_cqes[0].res() == static_cast<std::int32_t>(combined.size()));
  TE_CHECK(write_cqes[1].user_data() == 302);
  TE_CHECK(write_cqes[1].res() == 0);

  // Read back using different iovec split boundaries.
  std::vector<std::uint8_t> r0(400, 0xCC);
  std::vector<std::uint8_t> r1(700, 0xCC);
  std::vector<std::uint8_t> r2(combined.size() - r0.size() - r1.size(), 0xCC);
  const std::array<struct iovec, 3> read_iovs = {{
      {r0.data(), r0.size()},
      {r1.data(), r1.size()},
      {r2.data(), r2.size()},
  }};

  {
    Sqe* sqe = ring->GetSqe();
    TE_CHECK(sqe != nullptr);
    PrepReadv(sqe, file.fd, read_iovs.data(),
              static_cast<std::uint32_t>(read_iovs.size()), kOffset, 303);
  }

  auto read_cqes = WaitAndReap(*ring, 1);
  TE_CHECK(read_cqes[0].user_data() == 303);
  TE_CHECK(read_cqes[0].res() == static_cast<std::int32_t>(combined.size()));

  std::vector<std::uint8_t> got;
  for (const auto* part : {&r0, &r1, &r2}) {
    got.insert(got.end(), part->begin(), part->end());
  }
  TE_CHECK(got == combined);
}

void TestCurrentFileOffset() {
  ScopedTempFile file;
  auto ring = MakeRing();

  const auto part1 = MakePattern(100, 21);
  const auto part2 = MakePattern(150, 22);

  {
    Sqe* sqe = ring->GetSqe();
    TE_CHECK(sqe != nullptr);
    PrepWrite(sqe, file.fd, part1.data(),
              static_cast<std::uint32_t>(part1.size()), kCurrentFileOffset,
              401);
    sqe->flags |= ToSqeFlagBits(SqeFlag::kIoLink);
  }
  {
    Sqe* sqe = ring->GetSqe();
    TE_CHECK(sqe != nullptr);
    PrepWrite(sqe, file.fd, part2.data(),
              static_cast<std::uint32_t>(part2.size()), kCurrentFileOffset,
              402);
  }

  auto cqes = WaitAndReap(*ring, 2);
  TE_CHECK(cqes[0].res() == static_cast<std::int32_t>(part1.size()));
  TE_CHECK(cqes[1].res() == static_cast<std::int32_t>(part2.size()));
  TE_CHECK(::lseek(file.fd, 0, SEEK_CUR) ==
           static_cast<off_t>(part1.size() + part2.size()));

  TE_CHECK(::lseek(file.fd, 0, SEEK_SET) == 0);
  std::vector<std::uint8_t> read_buf(part1.size() + part2.size(), 0xDD);
  {
    Sqe* sqe = ring->GetSqe();
    TE_CHECK(sqe != nullptr);
    PrepRead(sqe, file.fd, read_buf.data(),
             static_cast<std::uint32_t>(read_buf.size()), kCurrentFileOffset,
             403);
  }
  auto rcqes = WaitAndReap(*ring, 1);
  TE_CHECK(rcqes[0].res() == static_cast<std::int32_t>(read_buf.size()));
  TE_CHECK(std::equal(part1.begin(), part1.end(), read_buf.begin()));
  TE_CHECK(std::equal(part2.begin(), part2.end(),
                      read_buf.begin() + static_cast<std::ptrdiff_t>(part1.size())));
}

void TestShortReadAndEof() {
  ScopedTempFile file;
  auto ring = MakeRing();

  const std::size_t kDataLen = 300;
  const auto data = MakePattern(kDataLen, 31);
  {
    Sqe* sqe = ring->GetSqe();
    TE_CHECK(sqe != nullptr);
    PrepWrite(sqe, file.fd, data.data(), static_cast<std::uint32_t>(data.size()),
              0, 501);
  }
  auto wcqes = WaitAndReap(*ring, 1);
  TE_CHECK(wcqes[0].res() == static_cast<std::int32_t>(kDataLen));

  // Request N + 128 bytes: must return N and leave trailing guard bytes intact.
  constexpr std::uint8_t kGuard = 0x5A;
  std::vector<std::uint8_t> buf(kDataLen + 128, kGuard);
  {
    Sqe* sqe = ring->GetSqe();
    TE_CHECK(sqe != nullptr);
    PrepRead(sqe, file.fd, buf.data(), static_cast<std::uint32_t>(buf.size()),
             0, 502);
  }
  auto rcqes = WaitAndReap(*ring, 1);
  TE_CHECK(rcqes[0].user_data() == 502);
  TE_CHECK(rcqes[0].res() == static_cast<std::int32_t>(kDataLen));
  TE_CHECK(std::equal(data.begin(), data.end(), buf.begin()));
  for (std::size_t i = kDataLen; i < buf.size(); ++i) {
    TE_CHECK(buf[i] == kGuard);
  }

  // Read at EOF: must return 0.
  {
    Sqe* sqe = ring->GetSqe();
    TE_CHECK(sqe != nullptr);
    PrepRead(sqe, file.fd, buf.data(), 128, kDataLen, 503);
  }
  auto eof_cqes = WaitAndReap(*ring, 1);
  TE_CHECK(eof_cqes[0].user_data() == 503);
  TE_CHECK(eof_cqes[0].res() == 0);
}

void TestShortIoAndLinkCancellation() {
  auto ring = MakeRing();

  // 1) Short read on pipe linked via kIoLink to PrepNop:
  //    On Linux 6.8 io_uring, short reads set REQ_F_FAIL and cancel subsequent
  //    kIoLink SQEs with -ECANCELED.
  {
    ScopedPipe pipe;
    const auto payload = MakePattern(100, 41);
    TE_CHECK(::write(pipe.fds[1], payload.data(), payload.size()) ==
             static_cast<ssize_t>(payload.size()));

    std::vector<std::uint8_t> read_buf(payload.size() + 256, 0xA5);
    Sqe* sqe1 = ring->GetSqe();
    TE_CHECK(sqe1 != nullptr);
    PrepRead(sqe1, pipe.fds[0], read_buf.data(),
             static_cast<std::uint32_t>(read_buf.size()), 0, 601);
    sqe1->flags |= ToSqeFlagBits(SqeFlag::kIoLink);

    Sqe* sqe2 = ring->GetSqe();
    TE_CHECK(sqe2 != nullptr);
    PrepNop(sqe2, 602);

    auto cqes = WaitAndReap(*ring, 2);
    TE_CHECK(cqes[0].user_data() == 601);
    TE_CHECK(cqes[0].res() == static_cast<std::int32_t>(payload.size()));
    TE_CHECK(std::equal(payload.begin(), payload.end(), read_buf.begin()));
    TE_CHECK(cqes[1].user_data() == 602);
    TE_CHECK(cqes[1].res() == -ECANCELED);
  }

  // 2) Short write on a nearly full non-blocking pipe linked via kIoLink to
  //    PrepNop: write returns a partial positive count (0 < res < write_len),
  //    and Linux 6.8 io_uring cancels the linked NOP with -ECANCELED.
  {
    ScopedPipe pipe(O_NONBLOCK);
    const int pipe_cap = ::fcntl(pipe.fds[1], F_GETPIPE_SZ);
    TE_CHECK(pipe_cap > 4096);

    // Leave 1 full 4KB page free in the pipe buffer (Linux pipes track
    // fullness by page-sized pipe_buffer slots).
    const std::size_t fill_bytes = static_cast<std::size_t>(pipe_cap) - 4096;
    std::vector<std::uint8_t> filler(fill_bytes, 0x33);
    std::size_t filled = 0;
    while (filled < fill_bytes) {
      const ssize_t n =
          ::write(pipe.fds[1], filler.data() + filled, fill_bytes - filled);
      TE_CHECK(n > 0);
      filled += static_cast<std::size_t>(n);
    }

    // Write 8192 bytes (> PIPE_BUF so POSIX allows partial write).
    const auto big_payload = MakePattern(8192, 42);
    Sqe* sqe1 = ring->GetSqe();
    TE_CHECK(sqe1 != nullptr);
    PrepWrite(sqe1, pipe.fds[1], big_payload.data(),
              static_cast<std::uint32_t>(big_payload.size()), 0, 611);
    sqe1->flags |= ToSqeFlagBits(SqeFlag::kIoLink);

    Sqe* sqe2 = ring->GetSqe();
    TE_CHECK(sqe2 != nullptr);
    PrepNop(sqe2, 612);

    auto cqes = WaitAndReap(*ring, 2);
    TE_CHECK(cqes[0].user_data() == 611);
    TE_CHECK(cqes[0].res() > 0);
    TE_CHECK(cqes[0].res() < static_cast<std::int32_t>(big_payload.size()));
    TE_CHECK(cqes[1].user_data() == 612);
    TE_CHECK(cqes[1].res() == -ECANCELED);
    std::printf(
        "pipe short write test: wrote %d / %zu bytes, linked NOP res=%d\n",
        cqes[0].res(), big_payload.size(), cqes[1].res());
  }

  // 3) Regular file short read linked via kIoLink to PrepNop also cancels.
  {
    ScopedTempFile file;
    const auto payload = MakePattern(100, 43);
    TE_CHECK(::write(file.fd, payload.data(), payload.size()) ==
             static_cast<ssize_t>(payload.size()));
    std::vector<std::uint8_t> read_buf(payload.size() + 256, 0xA5);
    Sqe* sqe1 = ring->GetSqe();
    TE_CHECK(sqe1 != nullptr);
    PrepRead(sqe1, file.fd, read_buf.data(),
             static_cast<std::uint32_t>(read_buf.size()), 0, 615);
    sqe1->flags |= ToSqeFlagBits(SqeFlag::kIoLink);

    Sqe* sqe2 = ring->GetSqe();
    TE_CHECK(sqe2 != nullptr);
    PrepNop(sqe2, 616);

    auto cqes = WaitAndReap(*ring, 2);
    TE_CHECK(cqes[0].user_data() == 615);
    TE_CHECK(cqes[0].res() == static_cast<std::int32_t>(payload.size()));
    TE_CHECK(cqes[1].user_data() == 616);
    TE_CHECK(cqes[1].res() == -ECANCELED);
  }

  // 4) Short read linked via kIoHardlink does NOT cancel the linked PrepNop.
  {
    ScopedPipe pipe;
    const auto payload = MakePattern(100, 44);
    TE_CHECK(::write(pipe.fds[1], payload.data(), payload.size()) ==
             static_cast<ssize_t>(payload.size()));

    std::vector<std::uint8_t> read_buf(payload.size() + 256, 0xA5);
    Sqe* sqe1 = ring->GetSqe();
    TE_CHECK(sqe1 != nullptr);
    PrepRead(sqe1, pipe.fds[0], read_buf.data(),
             static_cast<std::uint32_t>(read_buf.size()), 0, 617);
    sqe1->flags |= ToSqeFlagBits(SqeFlag::kIoHardlink);

    Sqe* sqe2 = ring->GetSqe();
    TE_CHECK(sqe2 != nullptr);
    PrepNop(sqe2, 618);

    auto cqes = WaitAndReap(*ring, 2);
    TE_CHECK(cqes[0].user_data() == 617);
    TE_CHECK(cqes[0].res() == static_cast<std::int32_t>(payload.size()));
    TE_CHECK(cqes[1].user_data() == 618);
    TE_CHECK(cqes[1].res() == 0);
  }

  // 5) Negative error (< 0) cancels the subsequent kIoLink SQE.
  {
    std::uint8_t buf[16] = {};
    Sqe* sqe1 = ring->GetSqe();
    TE_CHECK(sqe1 != nullptr);
    PrepRead(sqe1, -1, buf, sizeof(buf), 0, 621);
    sqe1->flags |= ToSqeFlagBits(SqeFlag::kIoLink);

    Sqe* sqe2 = ring->GetSqe();
    TE_CHECK(sqe2 != nullptr);
    PrepNop(sqe2, 622);

    auto cqes = WaitAndReap(*ring, 2);
    TE_CHECK(cqes[0].user_data() == 621);
    TE_CHECK(cqes[0].res() == -EBADF);
    TE_CHECK(cqes[1].user_data() == 622);
    TE_CHECK(cqes[1].res() == -ECANCELED);
  }
}

}  // namespace

int main() {
  TestSqeEncodingAndNullSafety();
  TestWriteLinkedFdatasyncAndRandomRead();
  TestWritevFsyncReadvRoundTrip();
  TestCurrentFileOffset();
  TestShortReadAndEof();
  TestShortIoAndLinkCancellation();
  std::printf("te_io_uring_ops_file_test PASSED\n");
  return 0;
}
