#include "net_io_uring_poller.h"

#include "te/io_uring/io_ring.h"
#include "te/net/base/countdown_latch.h"
#include "te/net/base/current_thread.h"
#include "te/net/base/logging.h"
#include "te/net/buffer.h"
#include "te/net/channel.h"
#include "te/net/event_loop.h"
#include "te/net/inet_address.h"
#include "te/net/tcp_client.h"
#include "te/net/tcp_connection.h"
#include "te/net/tcp_server.h"

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <dirent.h>
#include <iostream>
#include <memory>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <sys/time.h>
#include <thread>
#include <unistd.h>

namespace {

std::atomic<int> failures{0};

void Check(bool condition, const char* expression, int line) {
  if (!condition) {
    std::cerr << "line " << line << ": check failed: " << expression << '\n';
    failures.fetch_add(1, std::memory_order_relaxed);
  }
}

#define CHECK(expression) Check((expression), #expression, __LINE__)

te::net::EventLoop::PollerFactory MakePollerFactory() {
  return [](te::net::EventLoop* loop) -> std::unique_ptr<te::net::Poller> {
    return te::net::IoUringPoller::Create(loop);
  };
}

struct SocketPair {
  int fds[2] = {-1, -1};

  SocketPair() {
    const int rc = ::socketpair(
        AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, fds);
    CHECK(rc == 0);
  }

  ~SocketPair() {
    if (fds[0] >= 0) {
      ::close(fds[0]);
    }
    if (fds[1] >= 0) {
      ::close(fds[1]);
    }
  }

  SocketPair(const SocketPair&) = delete;
  SocketPair& operator=(const SocketPair&) = delete;

  bool WriteByte(char b) const { return ::write(fds[1], &b, 1) == 1; }

  bool ReadByte(char* out) const { return ::read(fds[0], out, 1) == 1; }
};

bool WriteAll(int fd, const void* data, std::size_t len) {
  const char* p = static_cast<const char*>(data);
  std::size_t remaining = len;
  while (remaining > 0) {
    const ssize_t n = ::write(fd, p, remaining);
    if (n > 0) {
      p += n;
      remaining -= static_cast<std::size_t>(n);
    } else if (n < 0 && errno == EINTR) {
      continue;
    } else {
      return false;
    }
  }
  return true;
}

bool ReadExact(int fd, std::string* out, std::size_t len) {
  out->clear();
  out->reserve(len);
  char buf[4096];
  while (out->size() < len) {
    const std::size_t want =
        std::min(sizeof(buf), len - out->size());
    const ssize_t n = ::read(fd, buf, want);
    if (n > 0) {
      out->append(buf, static_cast<std::size_t>(n));
    } else if (n < 0 && errno == EINTR) {
      continue;
    } else {
      return false;
    }
  }
  return true;
}

int ConnectLoopback(std::uint16_t port) {
  const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
  if (fd < 0) {
    return -1;
  }
  struct timeval tv {};
  tv.tv_sec = 5;
  tv.tv_usec = 0;
  (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  (void)::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

  sockaddr_in addr {};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  int rc = 0;
  do {
    rc = ::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
  } while (rc < 0 && errno == EINTR);
  if (rc != 0) {
    ::close(fd);
    return -1;
  }
  return fd;
}

int CountOpenFds() {
  DIR* dir = ::opendir("/proc/self/fd");
  if (dir == nullptr) {
    return -1;
  }
  int count = 0;
  for (;;) {
    struct dirent* ent = ::readdir(dir);
    if (ent == nullptr) {
      break;
    }
    if (std::strcmp(ent->d_name, ".") == 0 ||
        std::strcmp(ent->d_name, "..") == 0) {
      continue;
    }
    ++count;
  }
  ::closedir(dir);
  return count;
}

void TestLoopOnceZeroTimeoutAndChannelIO() {
  using te::net::Channel;
  using te::net::EventLoop;
  using te::net::Timestamp;

  EventLoop loop(MakePollerFactory());
  SocketPair sp;
  Channel ch(&loop, sp.fds[0]);

  CHECK(!loop.HasChannel(&ch));
  CHECK(ch.OwnerLoop() == &loop);

  int read_calls = 0;
  int write_calls = 0;
  bool event_handling_inside = false;
  bool ts_valid = false;
  ch.SetReadCallback([&](Timestamp ts) {
    ++read_calls;
    event_handling_inside = loop.EventHandling();
    ts_valid = ts.Valid();
  });
  ch.SetWriteCallback([&]() { ++write_calls; });

  ch.EnableReading();
  CHECK(loop.HasChannel(&ch));

  int functor_calls = 0;
  loop.QueueInLoop([&]() { ++functor_calls; });

  const auto start = std::chrono::steady_clock::now();
  loop.LoopOnce(0);
  const auto elapsed_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - start)
          .count();
  CHECK(elapsed_ms < 500);
  CHECK(loop.Iteration() == 1);
  CHECK(loop.PollReturnTime().Valid());
  CHECK(functor_calls == 1);
  CHECK(loop.QueueSize() == 0);
  CHECK(read_calls == 0);

  // Leave the byte unread: one-shot poll must re-arm next Poll() and report
  // readiness again (level-triggered semantics).
  CHECK(sp.WriteByte('Z'));
  loop.LoopOnce(0);
  CHECK(read_calls == 1);
  CHECK(event_handling_inside);
  CHECK(ts_valid);
  loop.LoopOnce(0);
  CHECK(read_calls == 2);

  char received = '\0';
  CHECK(sp.ReadByte(&received));
  CHECK(received == 'Z');
  loop.LoopOnce(0);
  CHECK(read_calls == 2);

  // UpdateChannel while the read poll is in flight cancels and re-arms.
  ch.EnableWriting();
  loop.LoopOnce(0);
  CHECK(write_calls >= 1);
  const int write_calls_before = write_calls;
  ch.DisableWriting();
  loop.LoopOnce(0);
  CHECK(write_calls == write_calls_before);
  CHECK(read_calls == 2);

  ch.DisableAll();
  ch.Remove();
  CHECK(!loop.HasChannel(&ch));
}

void TestTimersRunAfterRunEveryAndCancel() {
  using te::net::EventLoop;
  using te::net::TimerId;

  EventLoop loop(MakePollerFactory());
  bool canceled_fired = false;
  bool after_fired = false;
  bool timed_out = false;
  int every_count = 0;

  const TimerId canceled_id = loop.RunAfter(0.01, [&]() {
    canceled_fired = true;
  });
  loop.Cancel(canceled_id);

  TimerId every_id;
  every_id = loop.RunEvery(0.02, [&]() {
    ++every_count;
    if (every_count == 3) {
      loop.Cancel(every_id);
    }
  });

  loop.RunAfter(0.5, [&]() {
    after_fired = true;
    loop.Quit();
  });
  loop.RunAfter(5.0, [&]() {
    timed_out = true;
    loop.Quit();
  });

  loop.Loop();

  CHECK(!timed_out);
  CHECK(after_fired);
  CHECK(!canceled_fired);
  CHECK(every_count == 3);
}

void TestCrossThreadQueueInLoopAndWakeup() {
  using te::net::CountDownLatch;
  using te::net::EventLoop;

  constexpr int kTasks = 200;
  EventLoop* loop_ptr = nullptr;
  CountDownLatch ready(1);
  CountDownLatch teardown_ready(1);
  std::atomic<int> ran{0};
  std::atomic<int> loop_thread_tid{0};
  std::thread loop_thread([&]() {
    EventLoop loop(MakePollerFactory());
    loop_ptr = &loop;
    loop_thread_tid.store(te::net::current_thread::Tid(),
                          std::memory_order_release);
    ready.CountDown();
    loop.Loop();
    teardown_ready.Wait();
  });

  ready.Wait();
  CHECK(loop_thread_tid.load(std::memory_order_acquire) !=
        te::net::current_thread::Tid());

  const auto start = std::chrono::steady_clock::now();
  for (int i = 0; i < 4; ++i) {
    loop_ptr->Wakeup();
  }
  for (int i = 0; i < kTasks; ++i) {
    loop_ptr->QueueInLoop([&]() {
      const int done = ran.fetch_add(1, std::memory_order_acq_rel) + 1;
      if (done == kTasks) {
        loop_ptr->Quit();
      }
    });
  }
  teardown_ready.CountDown();
  loop_thread.join();
  const auto elapsed_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - start)
          .count();

  CHECK(elapsed_ms < 2000);
  CHECK(ran.load(std::memory_order_acquire) == kTasks);
}

void TestTcpServerClientLoopbackEcho() {
  using te::net::EventLoop;
  using te::net::InetAddress;
  using te::net::TcpClient;
  using te::net::TcpConnectionPtr;
  using te::net::TcpServer;

  EventLoop loop(MakePollerFactory());
  TcpServer server(&loop, InetAddress(0, true, false), "IoUringEchoServer");
  server.SetThreadNum(0);

  int server_connected = 0;
  int server_disconnected = 0;
  int client_disconnected = 0;
  bool echo_ok = false;
  bool timed_out = false;

  const std::string payload =
      "io_uring-poller-echo:" + std::string(512, 'x');

  server.SetConnectionCallback([&](const TcpConnectionPtr& conn) {
    if (conn->Connected()) {
      ++server_connected;
    } else if (conn->Disconnected()) {
      ++server_disconnected;
      if (server_disconnected >= 1 && client_disconnected >= 1) {
        loop.Quit();
      }
    }
  });
  server.SetMessageCallback([](const TcpConnectionPtr& conn,
                               te::net::Buffer* buf,
                               te::net::Timestamp) { conn->Send(buf); });

  CHECK(server.Start());
  const InetAddress server_addr = server.LocalAddress();
  CHECK(server_addr.Port() > 0);

  TcpClient client(&loop, server_addr, "IoUringEchoClient");
  std::string received;
  client.SetConnectionCallback([&](const TcpConnectionPtr& conn) {
    if (conn->Connected()) {
      conn->Send(payload);
    } else if (conn->Disconnected()) {
      ++client_disconnected;
      if (server_disconnected >= 1 && client_disconnected >= 1) {
        loop.Quit();
      }
    }
  });
  client.SetMessageCallback([&](const TcpConnectionPtr&,
                                te::net::Buffer* buf,
                                te::net::Timestamp) {
    received.append(buf->RetrieveAllAsString());
    if (received.size() >= payload.size()) {
      echo_ok = (received == payload);
      client.Disconnect();
    }
  });

  client.Connect();
  const auto watchdog = loop.RunAfter(5.0, [&]() {
    timed_out = true;
    loop.Quit();
  });
  loop.Loop();
  loop.Cancel(watchdog);

  CHECK(!timed_out);
  CHECK(server_connected == 1);
  CHECK(echo_ok);
  CHECK(server_disconnected == 1);
  CHECK(client_disconnected == 1);
}

void TestHighFrequencyConnectDisconnectChurn() {
  using te::net::Buffer;
  using te::net::CountDownLatch;
  using te::net::EventLoop;
  using te::net::InetAddress;
  using te::net::TcpConnectionPtr;
  using te::net::TcpServer;

  const int fd_before = CountOpenFds();
  constexpr int kConnections = 120;
  {
    std::atomic<int> connected{0};
    std::atomic<int> disconnected{0};
    std::atomic<bool> started{false};
    std::atomic<std::uint16_t> port{0};
    CountDownLatch ready(1);
    CountDownLatch teardown_ready(1);
    EventLoop* loop_ptr = nullptr;

    std::thread loop_thread([&]() {
      EventLoop loop(MakePollerFactory());
      loop_ptr = &loop;
      TcpServer server(&loop, InetAddress(0, true, false), "ChurnServer");
      server.SetThreadNum(0);
      server.SetConnectionCallback([&](const TcpConnectionPtr& conn) {
        if (conn->Connected()) {
          connected.fetch_add(1, std::memory_order_relaxed);
        } else if (conn->Disconnected()) {
          disconnected.fetch_add(1, std::memory_order_relaxed);
        }
      });
      server.SetMessageCallback(
          [](const TcpConnectionPtr& conn, Buffer* buf, te::net::Timestamp) {
            conn->Send(buf);
          });
      const bool ok = server.Start();
      started.store(ok, std::memory_order_release);
      port.store(server.LocalAddress().Port(), std::memory_order_release);
      ready.CountDown();
      if (ok) {
        loop.Loop();
      }
      teardown_ready.Wait();
    });

    ready.Wait();
    if (!started.load(std::memory_order_acquire)) {
      teardown_ready.CountDown();
      loop_thread.join();
      CHECK(false);
    } else {
      const std::uint16_t server_port = port.load(std::memory_order_acquire);
      CHECK(server_port > 0);
      int echoed = 0;
      for (int i = 0; i < kConnections; ++i) {
        const int fd = ConnectLoopback(server_port);
        if (fd < 0) {
          continue;
        }
        const std::string payload =
            "churn-" + std::to_string(i) + "-" +
            std::string(32, static_cast<char>('a' + (i % 26)));
        std::string reply;
        if (WriteAll(fd, payload.data(), payload.size()) &&
            ReadExact(fd, &reply, payload.size()) && reply == payload) {
          ++echoed;
        }
        ::close(fd);
      }
      CHECK(echoed == kConnections);

      const auto deadline =
          std::chrono::steady_clock::now() + std::chrono::seconds(10);
      while (disconnected.load(std::memory_order_acquire) < kConnections &&
             std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
      }
      CHECK(connected.load(std::memory_order_acquire) == kConnections);
      CHECK(disconnected.load(std::memory_order_acquire) == kConnections);

      loop_ptr->QueueInLoop([&]() { loop_ptr->Quit(); });
      teardown_ready.CountDown();
      loop_thread.join();
    }
  }
  const int fd_after = CountOpenFds();
  CHECK(fd_after == fd_before);
}

}  // namespace

int main() {
  te::net::Logger::SetLogLevel(te::net::Logger::kError);

  {
    auto probe = te::io_uring::IoUring::Create(te::io_uring::RingOptions{});
    if (!probe) {
      std::cout << "[SKIP] io_uring unavailable: "
                << probe.status().ToString() << '\n';
      return 0;
    }
  }

  TestLoopOnceZeroTimeoutAndChannelIO();
  TestTimersRunAfterRunEveryAndCancel();
  TestCrossThreadQueueInLoopAndWakeup();
  TestTcpServerClientLoopbackEcho();
  TestHighFrequencyConnectDisconnectChurn();

  if (failures.load(std::memory_order_relaxed) != 0) {
    std::cerr << failures.load(std::memory_order_relaxed)
              << " check(s) failed\n";
    return 1;
  }
  std::cout << "te_io_uring_net_poller_test PASSED\n";
  return 0;
}
