// Standalone F4.3 benchmark: raw Linux epoll vs te::io_uring for TCP loopback
// ping-pong and sequential WAL append + fdatasync.
//
// Dependencies: raw Linux headers + te::io_uring public headers only.

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <limits>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "te/io_uring/cqe.h"
#include "te/io_uring/io_ring.h"
#include "te/io_uring/ops_file.h"
#include "te/io_uring/ops_net.h"
#include "te/io_uring/sqe.h"
#include "te/io_uring/status.h"

namespace {

using te::io_uring::CqeView;
using te::io_uring::IoUring;
using te::io_uring::IsTransientNetError;
using te::io_uring::PrepFdatasync;
using te::io_uring::PrepRecv;
using te::io_uring::PrepSend;
using te::io_uring::PrepWrite;
using te::io_uring::RingOptions;
using te::io_uring::Sqe;
using te::io_uring::SqeFlag;
using te::io_uring::ToSqeFlagBits;

using Clock = std::chrono::steady_clock;

constexpr std::size_t kWalRecordSize = 256;
constexpr std::uint64_t kTagSend = 0x1001;
constexpr std::uint64_t kTagRecv = 0x1002;
constexpr std::uint64_t kWalWriteTag = 0x57414C57ULL;
constexpr std::uint64_t kWalSyncTag = 0x57414C53ULL;

[[noreturn]] void Fatal(const char* what) {
  const int err = errno;
  std::fprintf(stderr, "fatal: %s: %s (errno=%d)\n", what,
               err != 0 ? std::strerror(err) : "no errno", err);
  std::exit(1);
}

[[noreturn]] void FatalMsg(const std::string& message) {
  std::fprintf(stderr, "fatal: %s\n", message.c_str());
  std::exit(1);
}

double ToMicros(Clock::duration elapsed) {
  return std::chrono::duration<double, std::micro>(elapsed).count();
}

std::string FormatFixed(double value, int precision) {
  std::ostringstream out;
  out << std::fixed << std::setprecision(precision) << value;
  return out.str();
}

double Percentile(const std::vector<double>& sorted, double fraction) {
  if (sorted.empty()) {
    return 0.0;
  }
  const double rank = fraction * static_cast<double>(sorted.size());
  std::size_t index =
      rank <= 1.0 ? 0 : static_cast<std::size_t>(std::ceil(rank)) - 1;
  if (index >= sorted.size()) {
    index = sorted.size() - 1;
  }
  return sorted[index];
}

struct ScopedFd {
  int fd = -1;

  explicit ScopedFd(int value = -1) noexcept : fd(value) {}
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
    const int value = fd;
    fd = -1;
    return value;
  }
};

void ConfigureTcpFd(int fd) {
  int one = 1;
  if (::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)) != 0) {
    Fatal("setsockopt(TCP_NODELAY)");
  }
  const int flags = ::fcntl(fd, F_GETFL, 0);
  if (flags < 0) {
    Fatal("fcntl(F_GETFL)");
  }
  if (::fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) {
    Fatal("fcntl(F_SETFL)");
  }
}

struct LoopbackPair {
  ScopedFd client;
  ScopedFd server;

  LoopbackPair() {
    ScopedFd listener(::socket(AF_INET, SOCK_STREAM, 0));
    if (listener.fd < 0) {
      Fatal("socket(listener)");
    }
    int one = 1;
    if (::setsockopt(listener.fd, SOL_SOCKET, SO_REUSEADDR, &one,
                     sizeof(one)) != 0) {
      Fatal("setsockopt(SO_REUSEADDR)");
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (::bind(listener.fd, reinterpret_cast<sockaddr*>(&addr),
               sizeof(addr)) != 0) {
      Fatal("bind");
    }
    if (::listen(listener.fd, 1) != 0) {
      Fatal("listen");
    }
    socklen_t addr_len = sizeof(addr);
    if (::getsockname(listener.fd, reinterpret_cast<sockaddr*>(&addr),
                      &addr_len) != 0) {
      Fatal("getsockname");
    }

    ScopedFd client_sock(::socket(AF_INET, SOCK_STREAM, 0));
    if (client_sock.fd < 0) {
      Fatal("socket(client)");
    }
    if (::connect(client_sock.fd, reinterpret_cast<sockaddr*>(&addr),
                  sizeof(addr)) != 0) {
      Fatal("connect");
    }
    ScopedFd server_sock(::accept(listener.fd, nullptr, nullptr));
    if (server_sock.fd < 0) {
      Fatal("accept");
    }
    ConfigureTcpFd(client_sock.fd);
    ConfigureTcpFd(server_sock.fd);
    client.fd = client_sock.Release();
    server.fd = server_sock.Release();
  }
};

class EpollPingPong {
 public:
  EpollPingPong(int client_fd, int server_fd)
      : epfd_(::epoll_create1(EPOLL_CLOEXEC)) {
    if (epfd_ < 0) {
      Fatal("epoll_create1");
    }
    Add(client_fd);
    Add(server_fd);
  }

  ~EpollPingPong() noexcept {
    if (epfd_ >= 0) {
      ::close(epfd_);
    }
  }

  EpollPingPong(const EpollPingPong&) = delete;
  EpollPingPong& operator=(const EpollPingPong&) = delete;

  void SendAll(int fd, const std::uint8_t* buf, std::size_t len) {
    std::size_t sent = 0;
    while (sent < len) {
      const ssize_t n = ::send(fd, buf + sent, len - sent, MSG_NOSIGNAL);
      if (n > 0) {
        sent += static_cast<std::size_t>(n);
        continue;
      }
      if (n == 0) {
        FatalMsg("send returned 0");
      }
      if (errno == EINTR) {
        continue;
      }
      if (errno == EAGAIN || errno == EWOULDBLOCK) {
        WaitReady(fd, EPOLLOUT);
        continue;
      }
      Fatal("send");
    }
  }

  void RecvAll(int fd, std::uint8_t* buf, std::size_t len) {
    std::size_t recvd = 0;
    bool wait_readable = true;
    while (recvd < len) {
      if (wait_readable) {
        WaitReady(fd, EPOLLIN);
        wait_readable = false;
      }
      const ssize_t n = ::recv(fd, buf + recvd, len - recvd, 0);
      if (n > 0) {
        recvd += static_cast<std::size_t>(n);
        continue;
      }
      if (n == 0) {
        FatalMsg("recv returned 0 (peer closed)");
      }
      if (errno == EINTR) {
        continue;
      }
      if (errno == EAGAIN || errno == EWOULDBLOCK) {
        wait_readable = true;
        continue;
      }
      Fatal("recv");
    }
  }

 private:
  void Add(int fd) {
    epoll_event ev{};
    ev.events = EPOLLIN | EPOLLONESHOT;
    ev.data.fd = fd;
    if (::epoll_ctl(epfd_, EPOLL_CTL_ADD, fd, &ev) != 0) {
      Fatal("epoll_ctl(ADD)");
    }
  }

  void WaitReady(int fd, std::uint32_t events) {
    epoll_event ev{};
    ev.events = events | EPOLLONESHOT;
    ev.data.fd = fd;
    if (::epoll_ctl(epfd_, EPOLL_CTL_MOD, fd, &ev) != 0) {
      Fatal("epoll_ctl(MOD)");
    }
    for (;;) {
      epoll_event out{};
      const int n = ::epoll_wait(epfd_, &out, 1, 5000);
      if (n < 0) {
        if (errno == EINTR) {
          continue;
        }
        Fatal("epoll_wait");
      }
      if (n == 0) {
        FatalMsg("epoll_wait timed out");
      }
      if (out.data.fd != fd) {
        continue;
      }
      if ((out.events & EPOLLERR) != 0) {
        FatalMsg("epoll reported EPOLLERR");
      }
      return;
    }
  }

  int epfd_ = -1;
};

std::unique_ptr<IoUring> MakeRing(std::uint32_t entries) {
  RingOptions options;
  options.entries = entries;
  auto created = IoUring::Create(options);
  if (!created.ok()) {
    FatalMsg("IoUring::Create failed: " + created.status().ToString());
  }
  return std::move(*created);
}

void WaitCqes(IoUring& ring, std::size_t expected, CqeView* out) {
  std::size_t got = 0;
  CqeView buf[8];
  while (got < expected) {
    const auto wait_result = ring.SubmitAndWait(
        static_cast<std::uint32_t>(expected - got), std::chrono::seconds(5));
    if (!wait_result.ok()) {
      FatalMsg("SubmitAndWait failed: " + wait_result.status().ToString());
    }
    const std::size_t want =
        std::min(expected - got, sizeof(buf) / sizeof(buf[0]));
    const std::size_t n = ring.PeekBatchCqe(buf, want);
    if (n == 0) {
      FatalMsg("SubmitAndWait returned without CQEs");
    }
    for (std::size_t i = 0; i < n; ++i) {
      out[got + i] = buf[i];
    }
    ring.CqAdvance(n);
    got += n;
  }
}

void IoTransfer(IoUring& ring, int send_fd, const std::uint8_t* send_buf,
                std::size_t send_len, int recv_fd, std::uint8_t* recv_buf,
                std::size_t recv_len) {
  std::size_t sent = 0;
  std::size_t recvd = 0;
  while (sent < send_len || recvd < recv_len) {
    bool submitted_send = false;
    bool submitted_recv = false;
    if (sent < send_len) {
      Sqe* sqe = ring.GetSqe();
      if (sqe == nullptr) {
        FatalMsg("SQ ring full while preparing send");
      }
      PrepSend(sqe, send_fd, send_buf + sent,
               static_cast<std::uint32_t>(send_len - sent), MSG_NOSIGNAL,
               kTagSend);
      submitted_send = true;
    }
    if (recvd < recv_len) {
      Sqe* sqe = ring.GetSqe();
      if (sqe == nullptr) {
        FatalMsg("SQ ring full while preparing recv");
      }
      PrepRecv(sqe, recv_fd, recv_buf + recvd,
               static_cast<std::uint32_t>(recv_len - recvd), 0, kTagRecv);
      submitted_recv = true;
    }
    const std::size_t expected =
        (submitted_send ? 1U : 0U) + (submitted_recv ? 1U : 0U);
    CqeView cqes[2];
    WaitCqes(ring, expected, cqes);
    for (std::size_t i = 0; i < expected; ++i) {
      const CqeView& cqe = cqes[i];
      const std::int32_t res = cqe.res();
      if (cqe.user_data() == kTagSend) {
        if (res > 0) {
          sent += static_cast<std::size_t>(res);
        } else if (res == 0) {
          FatalMsg("io_uring send returned 0");
        } else if (!IsTransientNetError(res)) {
          FatalMsg("io_uring send failed: " + std::to_string(res));
        }
      } else if (cqe.user_data() == kTagRecv) {
        if (res > 0) {
          recvd += static_cast<std::size_t>(res);
        } else if (res == 0) {
          FatalMsg("io_uring recv hit EOF");
        } else if (!IsTransientNetError(res)) {
          FatalMsg("io_uring recv failed: " + std::to_string(res));
        }
      } else {
        FatalMsg("unexpected CQE user_data in ping-pong");
      }
    }
  }
}

struct EpollSession {
  LoopbackPair pair;
  EpollPingPong epoll;

  EpollSession() : pair(), epoll(pair.client.fd, pair.server.fd) {}

  void Ping(std::uint8_t* client_buf, std::uint8_t* server_buf,
            std::size_t len) {
    epoll.SendAll(pair.client.fd, client_buf, len);
    epoll.RecvAll(pair.server.fd, server_buf, len);
    epoll.SendAll(pair.server.fd, server_buf, len);
    epoll.RecvAll(pair.client.fd, client_buf, len);
  }
};

struct IoUringSession {
  LoopbackPair pair;
  std::unique_ptr<IoUring> ring;

  IoUringSession() : pair(), ring(MakeRing(64)) {}

  void Ping(std::uint8_t* client_buf, std::uint8_t* server_buf,
            std::size_t len) {
    IoTransfer(*ring, pair.client.fd, client_buf, len, pair.server.fd,
               server_buf, len);
    IoTransfer(*ring, pair.server.fd, server_buf, len, pair.client.fd,
               client_buf, len);
  }
};

template <typename PingFn>
std::vector<double> RunTimedPingPong(int iters, std::size_t payload,
                                     PingFn&& ping, std::atomic<int>* ready,
                                     std::atomic<bool>* go) {
  std::vector<std::uint8_t> client_buf(payload);
  std::vector<std::uint8_t> server_buf(payload, 0);
  for (std::size_t i = 0; i < payload; ++i) {
    client_buf[i] = static_cast<std::uint8_t>((i * 31U + 7U) & 0xFFU);
  }

  const int warmup = std::min(iters, 32);
  for (int i = 0; i < warmup; ++i) {
    ping(client_buf.data(), server_buf.data(), payload);
    if (std::memcmp(client_buf.data(), server_buf.data(), payload) != 0) {
      FatalMsg("ping-pong echo verification failed during warmup");
    }
  }

  ready->fetch_add(1, std::memory_order_release);
  while (!go->load(std::memory_order_acquire)) {
    std::this_thread::yield();
  }

  std::vector<double> samples;
  samples.reserve(static_cast<std::size_t>(iters));
  for (int i = 0; i < iters; ++i) {
    const auto start = Clock::now();
    ping(client_buf.data(), server_buf.data(), payload);
    const auto end = Clock::now();
    samples.push_back(ToMicros(end - start));
  }
  return samples;
}

struct BenchRow {
  std::string benchmark;
  std::string backend;
  int threads = 1;
  std::string size_batch;
  std::uint64_t ops = 0;
  double qps = 0.0;
  double mb_per_sec = 0.0;
  double p50_us = 0.0;
  double p99_us = 0.0;
  double p999_us = 0.0;
};

template <typename Session>
BenchRow RunPingPongCase(const char* backend, int threads, std::size_t payload,
                         int iters) {
  std::atomic<int> ready{0};
  std::atomic<bool> go{false};
  std::vector<std::vector<double>> per_thread_samples(
      static_cast<std::size_t>(threads));
  std::vector<std::thread> workers;
  workers.reserve(static_cast<std::size_t>(threads));

  for (int t = 0; t < threads; ++t) {
    workers.emplace_back([&, t]() {
      Session session;
      auto ping = [&session](std::uint8_t* client_buf,
                             std::uint8_t* server_buf, std::size_t len) {
        session.Ping(client_buf, server_buf, len);
      };
      per_thread_samples[static_cast<std::size_t>(t)] =
          RunTimedPingPong(iters, payload, ping, &ready, &go);
    });
  }

  while (ready.load(std::memory_order_acquire) < threads) {
    std::this_thread::yield();
  }
  const auto wall_start = Clock::now();
  go.store(true, std::memory_order_release);
  for (auto& worker : workers) {
    worker.join();
  }
  const auto wall_end = Clock::now();

  double elapsed_sec =
      std::chrono::duration<double>(wall_end - wall_start).count();
  if (elapsed_sec <= 0.0) {
    elapsed_sec = 1e-9;
  }

  const std::uint64_t ops =
      static_cast<std::uint64_t>(iters) * static_cast<std::uint64_t>(threads);
  std::vector<double> samples;
  samples.reserve(static_cast<std::size_t>(ops));
  for (const auto& thread_samples : per_thread_samples) {
    samples.insert(samples.end(), thread_samples.begin(),
                   thread_samples.end());
  }
  std::sort(samples.begin(), samples.end());

  BenchRow row;
  row.benchmark = "TCP PingPong";
  row.backend = backend;
  row.threads = threads;
  if (payload >= 1024 && payload % 1024 == 0) {
    row.size_batch = std::to_string(payload / 1024) + "KB";
  } else {
    row.size_batch = std::to_string(payload) + "B";
  }
  row.ops = ops;
  row.qps = static_cast<double>(ops) / elapsed_sec;
  const double total_bytes = static_cast<double>(ops) * 2.0 *
                             static_cast<double>(payload);
  row.mb_per_sec = total_bytes / elapsed_sec / 1e6;
  row.p50_us = Percentile(samples, 0.50);
  row.p99_us = Percentile(samples, 0.99);
  row.p999_us = Percentile(samples, 0.999);
  return row;
}

struct ScopedTempFile {
  int fd = -1;
  std::string path;

  ScopedTempFile() {
    char tmpl[] = "/tmp/te_io_uring_bench_wal_XXXXXX";
    fd = ::mkstemp(tmpl);
    if (fd < 0) {
      Fatal("mkstemp");
    }
    path = tmpl;
  }

  ~ScopedTempFile() noexcept {
    if (fd >= 0) {
      ::close(fd);
    }
    if (!path.empty()) {
      ::unlink(path.c_str());
    }
  }

  ScopedTempFile(const ScopedTempFile&) = delete;
  ScopedTempFile& operator=(const ScopedTempFile&) = delete;
};

std::vector<std::uint8_t> MakeWalBatchData(std::size_t max_records) {
  std::vector<std::uint8_t> data(max_records * kWalRecordSize);
  for (std::size_t i = 0; i < data.size(); ++i) {
    data[i] = static_cast<std::uint8_t>((i * 131U + 17U) & 0xFFU);
  }
  return data;
}

void SyncWriteAll(int fd, const std::uint8_t* data, std::size_t len) {
  std::size_t written = 0;
  while (written < len) {
    const ssize_t n = ::write(fd, data + written, len - written);
    if (n > 0) {
      written += static_cast<std::size_t>(n);
      continue;
    }
    if (n == 0) {
      FatalMsg("write returned 0");
    }
    if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
      continue;
    }
    Fatal("write");
  }
}

void SyncFdatasync(int fd) {
  for (;;) {
    if (::fdatasync(fd) == 0) {
      return;
    }
    if (errno == EINTR) {
      continue;
    }
    Fatal("fdatasync");
  }
}

void WriteBatchSync(int fd, const std::uint8_t* data, std::size_t len) {
  SyncWriteAll(fd, data, len);
  SyncFdatasync(fd);
}

void RunFdatasyncStandalone(IoUring& ring, int fd) {
  constexpr int kMaxCanceledRetries = 16;
  int canceled_retries = 0;
  for (;;) {
    Sqe* sqe = ring.GetSqe();
    if (sqe == nullptr) {
      FatalMsg("SQ ring full while preparing standalone fdatasync");
    }
    PrepFdatasync(sqe, fd, kWalSyncTag);
    CqeView cqe;
    WaitCqes(ring, 1, &cqe);
    if (cqe.user_data() != kWalSyncTag) {
      FatalMsg("unexpected CQE user_data for standalone fdatasync");
    }
    const std::int32_t res = cqe.res();
    if (res == 0) {
      return;
    }
    if (res == -ECANCELED) {
      if (++canceled_retries > kMaxCanceledRetries) {
        FatalMsg(
            "standalone fdatasync repeatedly canceled (-ECANCELED): " +
            std::to_string(canceled_retries));
      }
      continue;
    }
    if (res == -EINTR || res == -EAGAIN) {
      continue;
    }
    FatalMsg("io_uring fdatasync failed: " + std::to_string(res));
  }
}

void WriteBatchIoUring(IoUring& ring, int fd, const std::uint8_t* data,
                       std::uint32_t len, std::uint64_t base_offset) {
  std::size_t committed = 0;
  bool need_standalone_sync = false;

  for (;;) {
    if (committed == len) {
      if (need_standalone_sync) {
        RunFdatasyncStandalone(ring, fd);
      }
      return;
    }

    const std::uint32_t remaining =
        static_cast<std::uint32_t>(len - committed);
    Sqe* write_sqe = ring.GetSqe();
    if (write_sqe == nullptr) {
      FatalMsg("SQ ring full while preparing write");
    }
    Sqe* sync_sqe = ring.GetSqe();
    if (sync_sqe == nullptr) {
      FatalMsg("SQ ring full while preparing linked fdatasync");
    }
    PrepWrite(write_sqe, fd, data + committed, remaining,
              base_offset + static_cast<std::uint64_t>(committed),
              kWalWriteTag);
    write_sqe->flags |= ToSqeFlagBits(SqeFlag::kIoLink);
    PrepFdatasync(sync_sqe, fd, kWalSyncTag);

    CqeView cqes[2];
    WaitCqes(ring, 2, cqes);
    CqeView write_cqe;
    CqeView sync_cqe;
    bool have_write = false;
    bool have_sync = false;
    for (const CqeView& cqe : cqes) {
      if (cqe.user_data() == kWalWriteTag && !have_write) {
        write_cqe = cqe;
        have_write = true;
      } else if (cqe.user_data() == kWalSyncTag && !have_sync) {
        sync_cqe = cqe;
        have_sync = true;
      } else {
        FatalMsg("unexpected CQE user_data in write+sync pair");
      }
    }
    if (!have_write || !have_sync) {
      FatalMsg("incomplete write+sync CQE pair");
    }

    const std::int32_t write_res = write_cqe.res();
    const std::int32_t sync_res = sync_cqe.res();
    if (write_res < 0) {
      if (write_res == -EINTR || write_res == -EAGAIN) {
        // Transient write failure; the linked fdatasync was typically
        // canceled with -ECANCELED, so simply resubmit the pair.
        continue;
      }
      FatalMsg("io_uring write failed: " + std::to_string(write_res));
    }
    if (write_res == 0) {
      FatalMsg("io_uring write returned 0 with remaining payload");
    }
    if (static_cast<std::uint32_t>(write_res) > remaining) {
      FatalMsg("io_uring write reported more bytes than requested");
    }

    const std::uint32_t written = static_cast<std::uint32_t>(write_res);
    if (written < remaining) {
      // Short write: Linux 6.8 cancels the linked fdatasync with -ECANCELED.
      // Swallow that and resubmit the remainder with a fresh linked sync; a
      // kernel that let the sync run (res == 0) still needs a sync for the
      // remaining bytes, which the next linked pair provides.
      committed += written;
      if (sync_res == -ECANCELED || sync_res == 0 || sync_res == -EINTR ||
          sync_res == -EAGAIN) {
        continue;
      }
      FatalMsg("io_uring fdatasync after short write failed: " +
               std::to_string(sync_res));
    }

    committed += written;
    if (sync_res == 0) {
      if (committed == len) {
        return;
      }
      continue;
    }
    if (sync_res == -ECANCELED || sync_res == -EINTR || sync_res == -EAGAIN) {
      if (committed == len) {
        need_standalone_sync = true;
      }
      continue;
    }
    FatalMsg("io_uring fdatasync failed: " + std::to_string(sync_res));
  }
}

void ResetTempFile(int fd) {
  if (::ftruncate(fd, 0) != 0) {
    Fatal("ftruncate");
  }
  if (::lseek(fd, 0, SEEK_SET) < 0) {
    Fatal("lseek");
  }
}

BenchRow RunWalSync(int wal_records, int wal_batch) {
  ScopedTempFile file;
  const int max_batch_records = std::min(wal_batch, wal_records);
  const auto data =
      MakeWalBatchData(static_cast<std::size_t>(max_batch_records));

  const std::uint32_t warmup_bytes =
      static_cast<std::uint32_t>(max_batch_records) *
      static_cast<std::uint32_t>(kWalRecordSize);
  WriteBatchSync(file.fd, data.data(), warmup_bytes);
  ResetTempFile(file.fd);

  const std::size_t batch_count = static_cast<std::size_t>(
      (wal_records + wal_batch - 1) / wal_batch);
  std::vector<double> samples;
  samples.reserve(batch_count);

  int done = 0;
  const auto start = Clock::now();
  while (done < wal_records) {
    const int n = std::min(wal_batch, wal_records - done);
    const std::uint32_t bytes =
        static_cast<std::uint32_t>(n) *
        static_cast<std::uint32_t>(kWalRecordSize);
    const auto batch_start = Clock::now();
    WriteBatchSync(file.fd, data.data(), bytes);
    const auto batch_end = Clock::now();
    samples.push_back(ToMicros(batch_end - batch_start));
    done += n;
  }
  const auto end = Clock::now();

  double elapsed_sec = std::chrono::duration<double>(end - start).count();
  if (elapsed_sec <= 0.0) {
    elapsed_sec = 1e-9;
  }
  std::sort(samples.begin(), samples.end());

  BenchRow row;
  row.benchmark = "WAL append+fdatasync";
  row.backend = "sync";
  row.threads = 1;
  row.size_batch = std::to_string(wal_batch) + "x" +
                   std::to_string(kWalRecordSize) + "B";
  row.ops = static_cast<std::uint64_t>(wal_records);
  row.qps = static_cast<double>(wal_records) / elapsed_sec;
  const double total_bytes =
      static_cast<double>(wal_records) * static_cast<double>(kWalRecordSize);
  row.mb_per_sec = total_bytes / elapsed_sec / 1e6;
  row.p50_us = Percentile(samples, 0.50);
  row.p99_us = Percentile(samples, 0.99);
  row.p999_us = Percentile(samples, 0.999);
  return row;
}

BenchRow RunWalIoUring(int wal_records, int wal_batch) {
  ScopedTempFile file;
  auto ring = MakeRing(64);
  const int max_batch_records = std::min(wal_batch, wal_records);
  const auto data =
      MakeWalBatchData(static_cast<std::size_t>(max_batch_records));

  const std::uint32_t warmup_bytes =
      static_cast<std::uint32_t>(max_batch_records) *
      static_cast<std::uint32_t>(kWalRecordSize);
  WriteBatchIoUring(*ring, file.fd, data.data(), warmup_bytes, 0);
  ResetTempFile(file.fd);

  const std::size_t batch_count = static_cast<std::size_t>(
      (wal_records + wal_batch - 1) / wal_batch);
  std::vector<double> samples;
  samples.reserve(batch_count);

  int done = 0;
  std::uint64_t offset = 0;
  const auto start = Clock::now();
  while (done < wal_records) {
    const int n = std::min(wal_batch, wal_records - done);
    const std::uint32_t bytes =
        static_cast<std::uint32_t>(n) *
        static_cast<std::uint32_t>(kWalRecordSize);
    const auto batch_start = Clock::now();
    WriteBatchIoUring(*ring, file.fd, data.data(), bytes, offset);
    const auto batch_end = Clock::now();
    samples.push_back(ToMicros(batch_end - batch_start));
    offset += bytes;
    done += n;
  }
  const auto end = Clock::now();

  double elapsed_sec = std::chrono::duration<double>(end - start).count();
  if (elapsed_sec <= 0.0) {
    elapsed_sec = 1e-9;
  }
  std::sort(samples.begin(), samples.end());

  BenchRow row;
  row.benchmark = "WAL append+fdatasync";
  row.backend = "io_uring";
  row.threads = 1;
  row.size_batch = std::to_string(wal_batch) + "x" +
                   std::to_string(kWalRecordSize) + "B";
  row.ops = static_cast<std::uint64_t>(wal_records);
  row.qps = static_cast<double>(wal_records) / elapsed_sec;
  const double total_bytes =
      static_cast<double>(wal_records) * static_cast<double>(kWalRecordSize);
  row.mb_per_sec = total_bytes / elapsed_sec / 1e6;
  row.p50_us = Percentile(samples, 0.50);
  row.p99_us = Percentile(samples, 0.99);
  row.p999_us = Percentile(samples, 0.999);
  return row;
}

void PrintTable(const std::vector<BenchRow>& rows) {
  const std::vector<std::string> headers = {
      "Benchmark", "Backend", "Threads", "Size/Batch", "Ops",
      "QPS",       "MB/s",    "P50(us)",  "P99(us)",   "P99.9(us)"};

  std::vector<std::vector<std::string>> table;
  table.reserve(rows.size());
  for (const BenchRow& row : rows) {
    table.push_back({
        row.benchmark,
        row.backend,
        std::to_string(row.threads),
        row.size_batch,
        std::to_string(row.ops),
        FormatFixed(row.qps, 1),
        FormatFixed(row.mb_per_sec, 2),
        FormatFixed(row.p50_us, 2),
        FormatFixed(row.p99_us, 2),
        FormatFixed(row.p999_us, 2),
    });
  }

  std::vector<std::size_t> widths(headers.size(), 0);
  for (std::size_t i = 0; i < headers.size(); ++i) {
    widths[i] = headers[i].size();
  }
  for (const auto& cells : table) {
    for (std::size_t i = 0; i < cells.size(); ++i) {
      widths[i] = std::max(widths[i], cells[i].size());
    }
  }

  auto print_row = [&widths](const std::vector<std::string>& cells) {
    std::string line = "|";
    for (std::size_t i = 0; i < cells.size(); ++i) {
      line += ' ';
      line += cells[i];
      line.append(widths[i] - cells[i].size(), ' ');
      line += " |";
    }
    std::printf("%s\n", line.c_str());
  };

  print_row(headers);
  std::string separator = "|";
  for (std::size_t width : widths) {
    separator += std::string(width + 2, '-');
    separator += '|';
  }
  std::printf("%s\n", separator.c_str());
  for (const auto& cells : table) {
    print_row(cells);
  }
}

struct Options {
  int pingpong_iters = 2000;
  int wal_records = 500;
  int wal_batch = 16;
};

void Usage(const char* argv0) {
  std::printf(
      "Usage: %s [--pingpong-iters N] [--wal-records N] [--wal-batch N] "
      "[--quick]\n",
      argv0);
}

bool ParsePositiveInt(const char* text, int* out) {
  if (text == nullptr || *text == '\0') {
    return false;
  }
  errno = 0;
  char* end = nullptr;
  const long value = std::strtol(text, &end, 10);
  if (errno != 0 || end == text || *end != '\0' || value <= 0 ||
      value > 100000000L) {
    return false;
  }
  *out = static_cast<int>(value);
  return true;
}

Options ParseArgs(int argc, char** argv) {
  Options options;
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--quick") {
      options.pingpong_iters = 100;
      options.wal_records = 64;
      options.wal_batch = 8;
    } else if (arg == "--help" || arg == "-h") {
      Usage(argv[0]);
      std::exit(0);
    } else if (arg == "--pingpong-iters" || arg == "--wal-records" ||
               arg == "--wal-batch") {
      if (i + 1 >= argc) {
        FatalMsg("missing value for " + arg);
      }
      const char* value_text = argv[++i];
      int value = 0;
      if (!ParsePositiveInt(value_text, &value)) {
        FatalMsg("invalid positive integer for " + arg + ": " + value_text);
      }
      if (arg == "--pingpong-iters") {
        options.pingpong_iters = value;
      } else if (arg == "--wal-records") {
        options.wal_records = value;
      } else {
        options.wal_batch = value;
      }
    } else {
      FatalMsg("unknown argument: " + arg);
    }
  }
  const auto max_wal_batch =
      static_cast<long long>(std::numeric_limits<std::uint32_t>::max() /
                              kWalRecordSize);
  if (static_cast<long long>(options.wal_batch) > max_wal_batch) {
    FatalMsg("--wal-batch too large: " + std::to_string(options.wal_batch) +
             " (max " + std::to_string(max_wal_batch) + " records, " +
             std::to_string(max_wal_batch * kWalRecordSize) +
             " bytes to fit in uint32_t)");
  }
  return options;
}

}  // namespace

int main(int argc, char** argv) {
  const Options options = ParseArgs(argc, argv);

  std::printf("F4.3 epoll vs io_uring benchmark\n");
  std::printf(
      "  pingpong-iters=%d/thread  wal-records=%d  wal-batch=%d  "
      "wal-record-size=%zuB\n",
      options.pingpong_iters, options.wal_records, options.wal_batch,
      kWalRecordSize);
  std::printf(
      "  notes: pingpong RTT = client->server->client round trip; MB/s = "
      "1e6 bytes/s;\n");
  std::printf(
      "         WAL latency is per batch (write + fdatasync); WAL QPS is "
      "records/s.\n\n");

  std::vector<BenchRow> rows;
  const int thread_counts[] = {1, 4};
  const std::size_t payloads[] = {256, 4096};

  for (int threads : thread_counts) {
    for (std::size_t payload : payloads) {
      rows.push_back(RunPingPongCase<EpollSession>(
          "epoll", threads, payload, options.pingpong_iters));
      rows.push_back(RunPingPongCase<IoUringSession>(
          "io_uring", threads, payload, options.pingpong_iters));
    }
  }
  rows.push_back(RunWalSync(options.wal_records, options.wal_batch));
  rows.push_back(RunWalIoUring(options.wal_records, options.wal_batch));

  PrintTable(rows);
  return 0;
}
