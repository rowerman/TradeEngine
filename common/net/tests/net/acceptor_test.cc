#include "te/net/acceptor.h"

#include "te/net/base/countdown_latch.h"
#include "te/net/event_loop.h"
#include "te/net/event_loop_thread.h"
#include "te/net/inet_address.h"
#include "te/net/sockets_ops.h"

#include <atomic>
#include <cerrno>
#include <fcntl.h>
#include <iostream>
#include <poll.h>
#include <sys/socket.h>
#include <thread>
#include <type_traits>
#include <unistd.h>
#include <vector>

namespace {

std::atomic<int> failures{0};

void Check(bool condition, const char* expression, int line) {
  if (!condition) {
    std::cerr << "line " << line << ": check failed: " << expression << '\n';
    failures.fetch_add(1, std::memory_order_relaxed);
  }
}

#define CHECK(expression) Check((expression), #expression, __LINE__)

static_assert(!std::is_copy_constructible_v<te::net::Acceptor>);
static_assert(!std::is_copy_assignable_v<te::net::Acceptor>);

bool IsNonBlockingAndCloexec(int fd) {
  const int fl = ::fcntl(fd, F_GETFL, 0);
  const int fd_flags = ::fcntl(fd, F_GETFD, 0);
  return fl >= 0 && fd_flags >= 0 && (fl & O_NONBLOCK) != 0 &&
         (fd_flags & FD_CLOEXEC) != 0;
}

int ConnectBlockingClient(const te::net::InetAddress& server_addr) {
  const int fd =
      ::socket(server_addr.Family(), SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
  if (fd < 0) {
    return -1;
  }
  if (te::net::sockets::Connect(fd, server_addr.GetSockAddr()) < 0) {
    te::net::sockets::Close(fd);
    return -1;
  }
  return fd;
}

void TestNeverListenedDestructor() {
  te::net::EventLoop loop;
  te::net::InetAddress addr(0, true, false);
  te::net::Acceptor acceptor(&loop, addr);
  CHECK(!acceptor.Listening());
}

void TestInvalidAddressListenFailsNonFatally() {
  te::net::EventLoop loop;
  te::net::InetAddress invalid_addr("not-an-ip", 0);
  te::net::Acceptor acceptor(&loop, invalid_addr);
  CHECK(!acceptor.Listening());
  CHECK(!acceptor.LocalAddress().Valid());

  int saved_errno = 0;
  CHECK(!acceptor.Listen(&saved_errno));
  CHECK(saved_errno == EINVAL);
  CHECK(!acceptor.Listening());
}

void TestEphemeralPortDiscoveryAndIdempotentListen() {
  te::net::EventLoop loop;
  te::net::InetAddress addr(0, true, false);
  te::net::Acceptor acceptor(&loop, addr);

  int saved_errno = -1;
  CHECK(acceptor.Listen(&saved_errno));
  CHECK(saved_errno == 0);
  CHECK(acceptor.Listening());

  const te::net::InetAddress local = acceptor.LocalAddress();
  CHECK(local.Valid());
  CHECK(local.Family() == AF_INET);
  CHECK(local.ToIp() == "127.0.0.1");
  CHECK(local.Port() != 0);

  // Calling Listen() again is idempotent and succeeds.
  saved_errno = -1;
  CHECK(acceptor.Listen(&saved_errno));
  CHECK(saved_errno == 0);
  CHECK(acceptor.Listening());
  CHECK(acceptor.LocalAddress().Port() == local.Port());
}

void TestPortConflictReturnsEAddrInUse() {
  te::net::EventLoop loop;
  te::net::InetAddress addr(0, true, false);
  te::net::Acceptor first(&loop, addr);

  int err1 = -1;
  CHECK(first.Listen(&err1));
  CHECK(err1 == 0);

  const te::net::InetAddress bound = first.LocalAddress();
  CHECK(bound.Port() != 0);

  // Second Acceptor binding same IP:port must fail non-fatally with EADDRINUSE
  // and destruct cleanly.
  {
    te::net::Acceptor second(&loop, bound, false);
    int err2 = 0;
    CHECK(!second.Listen(&err2));
    CHECK(err2 == EADDRINUSE);
    CHECK(!second.Listening());
  }

  // First acceptor remains healthy and listening.
  CHECK(first.Listening());
}

void TestConcurrentConnections() {
  constexpr int kClients = 16;

  te::net::EventLoopThread server_thread(nullptr, "acceptor_srv");
  te::net::EventLoop* server_loop = server_thread.StartLoop();
  CHECK(server_loop != nullptr);

  te::net::CountDownLatch ready(1);
  te::net::CountDownLatch all_accepted(kClients);
  std::atomic<int> accepted_count{0};
  std::atomic<int> valid_fd_count{0};
  std::atomic<int> valid_peer_count{0};
  std::atomic<int> echo_byte_count{0};
  te::net::InetAddress listen_addr;
  te::net::Acceptor* acceptor_ptr = nullptr;

  server_loop->RunInLoop([&]() {
    auto* acceptor =
        new te::net::Acceptor(server_loop, te::net::InetAddress(0, true, false));
    acceptor_ptr = acceptor;
    acceptor->SetNewConnectionCallback(
        [&](int connfd, const te::net::InetAddress& peer_addr) {
          accepted_count.fetch_add(1, std::memory_order_relaxed);
          if (connfd >= 0 && IsNonBlockingAndCloexec(connfd)) {
            valid_fd_count.fetch_add(1, std::memory_order_relaxed);
          }
          if (peer_addr.Valid() && peer_addr.ToIp() == "127.0.0.1" &&
              peer_addr.Port() != 0) {
            valid_peer_count.fetch_add(1, std::memory_order_relaxed);
          }
          if (connfd >= 0) {
            const char byte = 'X';
            if (te::net::sockets::Write(connfd, &byte, 1) == 1) {
              echo_byte_count.fetch_add(1, std::memory_order_relaxed);
            }
            te::net::sockets::Close(connfd);
          }
          all_accepted.CountDown();
        });

    int err = 0;
    CHECK(acceptor->Listen(&err));
    CHECK(err == 0);
    listen_addr = acceptor->LocalAddress();
    ready.CountDown();
  });

  ready.Wait();
  CHECK(listen_addr.Valid());
  CHECK(listen_addr.Port() != 0);

  std::vector<std::thread> clients;
  clients.reserve(kClients);
  std::atomic<int> client_received{0};

  for (int i = 0; i < kClients; ++i) {
    clients.emplace_back([&]() {
      const int fd = ConnectBlockingClient(listen_addr);
      if (fd < 0) {
        return;
      }
      char buf = 0;
      if (te::net::sockets::Read(fd, &buf, 1) == 1 && buf == 'X') {
        client_received.fetch_add(1, std::memory_order_relaxed);
      }
      te::net::sockets::Close(fd);
    });
  }

  for (std::thread& t : clients) {
    t.join();
  }
  all_accepted.Wait();

  CHECK(accepted_count.load(std::memory_order_relaxed) == kClients);
  CHECK(valid_fd_count.load(std::memory_order_relaxed) == kClients);
  CHECK(valid_peer_count.load(std::memory_order_relaxed) == kClients);
  CHECK(echo_byte_count.load(std::memory_order_relaxed) == kClients);
  CHECK(client_received.load(std::memory_order_relaxed) == kClients);

  te::net::CountDownLatch destroyed(1);
  server_loop->RunInLoop([&]() {
    delete acceptor_ptr;
    acceptor_ptr = nullptr;
    destroyed.CountDown();
  });
  destroyed.Wait();
}

void TestUnsetCallbackClosesAcceptedFd() {
  te::net::EventLoopThread server_thread(nullptr, "acceptor_nocb");
  te::net::EventLoop* server_loop = server_thread.StartLoop();
  CHECK(server_loop != nullptr);

  te::net::CountDownLatch ready(1);
  te::net::InetAddress listen_addr;
  te::net::Acceptor* acceptor_ptr = nullptr;

  server_loop->RunInLoop([&]() {
    auto* acceptor =
        new te::net::Acceptor(server_loop, te::net::InetAddress(0, true, false));
    acceptor_ptr = acceptor;
    int err = 0;
    CHECK(acceptor->Listen(&err));
    CHECK(err == 0);
    listen_addr = acceptor->LocalAddress();
    ready.CountDown();
  });

  ready.Wait();

  const int fd = ConnectBlockingClient(listen_addr);
  CHECK(fd >= 0);
  if (fd >= 0) {
    struct pollfd pfd{};
    pfd.fd = fd;
    pfd.events = POLLIN;
    const int pr = ::poll(&pfd, 1, 2000);
    CHECK(pr > 0);
    char buf[8] = {};
    const ssize_t n = te::net::sockets::Read(fd, buf, sizeof(buf));
    // Server has no callback, so it immediately closes the accepted fd -> EOF.
    CHECK(n == 0);
    te::net::sockets::Close(fd);
  }

  te::net::CountDownLatch destroyed(1);
  server_loop->RunInLoop([&]() {
    delete acceptor_ptr;
    acceptor_ptr = nullptr;
    destroyed.CountDown();
  });
  destroyed.Wait();
}

void TestIPv6LoopbackIfAvailable() {
  int probe_err = 0;
  const int probe = te::net::sockets::CreateNonblocking(AF_INET6, &probe_err);
  if (probe < 0) {
    if (probe_err == EAFNOSUPPORT || probe_err == EPROTONOSUPPORT) {
      std::cout << "Skipping IPv6 Acceptor test: family unavailable\n";
      return;
    }
    CHECK(probe >= 0);
    return;
  }
  te::net::sockets::Close(probe);

  te::net::EventLoopThread server_thread(nullptr, "acceptor_v6");
  te::net::EventLoop* server_loop = server_thread.StartLoop();
  CHECK(server_loop != nullptr);

  te::net::CountDownLatch ready(1);
  te::net::CountDownLatch accepted(1);
  std::atomic<bool> skipped{false};
  std::atomic<bool> peer_ok{false};
  te::net::InetAddress listen_addr;
  te::net::Acceptor* acceptor_ptr = nullptr;

  server_loop->RunInLoop([&]() {
    auto* acceptor =
        new te::net::Acceptor(server_loop, te::net::InetAddress(0, true, true));
    acceptor_ptr = acceptor;
    acceptor->SetNewConnectionCallback(
        [&](int connfd, const te::net::InetAddress& peer_addr) {
          peer_ok.store(peer_addr.Valid() && peer_addr.Family() == AF_INET6 &&
                            peer_addr.ToIp() == "::1",
                        std::memory_order_release);
          te::net::sockets::Close(connfd);
          accepted.CountDown();
        });

    int err = 0;
    if (!acceptor->Listen(&err)) {
      if (err == EADDRNOTAVAIL || err == EAFNOSUPPORT) {
        std::cout << "Skipping IPv6 Acceptor test: bind unavailable\n";
        skipped.store(true, std::memory_order_release);
        ready.CountDown();
        return;
      }
      CHECK(false);
      skipped.store(true, std::memory_order_release);
      ready.CountDown();
      return;
    }
    listen_addr = acceptor->LocalAddress();
    CHECK(listen_addr.Valid());
    CHECK(listen_addr.Family() == AF_INET6);
    CHECK(listen_addr.ToIp() == "::1");
    CHECK(listen_addr.Port() != 0);
    ready.CountDown();
  });

  ready.Wait();

  if (!skipped.load(std::memory_order_acquire)) {
    const int fd = ConnectBlockingClient(listen_addr);
    CHECK(fd >= 0);
    if (fd >= 0) {
      accepted.Wait();
      CHECK(peer_ok.load(std::memory_order_acquire));
      te::net::sockets::Close(fd);
    }
  }

  te::net::CountDownLatch destroyed(1);
  server_loop->RunInLoop([&]() {
    delete acceptor_ptr;
    acceptor_ptr = nullptr;
    destroyed.CountDown();
  });
  destroyed.Wait();
}

}  // namespace

int main() {
  TestNeverListenedDestructor();
  TestInvalidAddressListenFailsNonFatally();
  TestEphemeralPortDiscoveryAndIdempotentListen();
  TestPortConflictReturnsEAddrInUse();
  TestConcurrentConnections();
  TestUnsetCallbackClosesAcceptedFd();
  TestIPv6LoopbackIfAvailable();

  if (failures.load(std::memory_order_relaxed) != 0) {
    std::cerr << failures.load(std::memory_order_relaxed)
              << " check(s) failed\n";
    return 1;
  }
  return 0;
}
