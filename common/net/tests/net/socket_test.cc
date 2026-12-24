#include "te/net/inet_address.h"
#include "te/net/socket.h"
#include "te/net/sockets_ops.h"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <sys/uio.h>
#include <type_traits>
#include <utility>

namespace {

int failures = 0;

void Check(bool condition, const char* expression, int line) {
  if (!condition) {
    std::cerr << "line " << line << ": check failed: " << expression << '\n';
    ++failures;
  }
}

#define CHECK(expression) Check((expression), #expression, __LINE__)

static_assert(!std::is_copy_constructible_v<te::net::Socket>);
static_assert(!std::is_copy_assignable_v<te::net::Socket>);
static_assert(std::is_move_constructible_v<te::net::Socket>);
static_assert(std::is_move_assignable_v<te::net::Socket>);

bool IsNonBlockingAndCloexec(int fd) {
  const int fl = ::fcntl(fd, F_GETFL, 0);
  const int fd_flags = ::fcntl(fd, F_GETFD, 0);
  return fl >= 0 && fd_flags >= 0 && (fl & O_NONBLOCK) != 0 &&
         (fd_flags & FD_CLOEXEC) != 0;
}

bool IsFdClosed(int fd) {
  errno = 0;
  return ::fcntl(fd, F_GETFD, 0) == -1 && errno == EBADF;
}

bool WaitForEvent(int fd, short events, int timeout_ms) {
  struct pollfd pfd{};
  pfd.fd = fd;
  pfd.events = events;
  const int ret = ::poll(&pfd, 1, timeout_ms);
  return ret > 0 && (pfd.revents & (events | POLLERR | POLLHUP)) != 0;
}

int GetIntSockOpt(int fd, int level, int optname) {
  int val = -1;
  socklen_t len = static_cast<socklen_t>(sizeof(val));
  if (::getsockopt(fd, level, optname, &val, &len) < 0) {
    return -1;
  }
  return val;
}

void TestSockAddrLenAndFormatting() {
  using te::net::InetAddress;
  namespace sockets = te::net::sockets;

  CHECK(sockets::SockAddrLen(nullptr) == 0);

  const InetAddress v4("127.0.0.1", 12345, false);
  const InetAddress v6("::1", 54321, true);
  CHECK(sockets::SockAddrLen(v4.GetSockAddr()) == sizeof(struct sockaddr_in));
  CHECK(sockets::SockAddrLen(v6.GetSockAddr()) == sizeof(struct sockaddr_in6));

  // Verify exact sockaddr_in (not sockaddr_storage) does not over-read under ASan.
  struct sockaddr_in exact_v4{};
  std::memcpy(&exact_v4, v4.GetSockAddr(), sizeof(exact_v4));
  const auto* exact_v4_ptr = reinterpret_cast<const struct sockaddr*>(&exact_v4);
  CHECK(sockets::SockAddrLen(exact_v4_ptr) == sizeof(struct sockaddr_in));

  char buf[64] = {};
  sockets::ToIp(buf, sizeof(buf), exact_v4_ptr);
  CHECK(std::string(buf) == "127.0.0.1");
  sockets::ToIpPort(buf, sizeof(buf), exact_v4_ptr);
  CHECK(std::string(buf) == "127.0.0.1:12345");

  sockets::ToIp(buf, sizeof(buf), v6.GetSockAddr());
  CHECK(std::string(buf) == "::1");
  sockets::ToIpPort(buf, sizeof(buf), v6.GetSockAddr());
  CHECK(std::string(buf) == "[::1]:54321");

  // Truncation & null guards.
  char tiny[6] = {};
  sockets::ToIpPort(tiny, sizeof(tiny), exact_v4_ptr);
  CHECK(std::string(tiny) == "127.0");
  sockets::ToIp(tiny, sizeof(tiny), nullptr);
  CHECK(tiny[0] == '\0');
  sockets::ToIpPort(tiny, sizeof(tiny), nullptr);
  CHECK(tiny[0] == '\0');
  sockets::ToIp(nullptr, 0, exact_v4_ptr);
  sockets::ToIpPort(nullptr, 0, exact_v4_ptr);
}

void TestFlagsAndRaiiAndMove() {
  using te::net::Socket;
  namespace sockets = te::net::sockets;

  int raw_fd = -1;
  {
    Socket sock(sockets::CreateNonblockingOrDie(AF_INET));
    CHECK(sock.Valid());
    raw_fd = sock.Fd();
    CHECK(raw_fd >= 0);
    CHECK(IsNonBlockingAndCloexec(raw_fd));
  }
  CHECK(IsFdClosed(raw_fd));

  // Move construction.
  int moved_fd = -1;
  {
    Socket a(sockets::CreateNonblockingOrDie(AF_INET));
    moved_fd = a.Fd();
    CHECK(a.Valid());
    Socket b(std::move(a));
    CHECK(!a.Valid());
    CHECK(a.Fd() == -1);
    CHECK(b.Valid());
    CHECK(b.Fd() == moved_fd);
    CHECK(!IsFdClosed(moved_fd));
  }
  CHECK(IsFdClosed(moved_fd));

  // Move assignment closes previous fd and transfers ownership.
  const int fd1 = sockets::CreateNonblockingOrDie(AF_INET);
  const int fd2 = sockets::CreateNonblockingOrDie(AF_INET);
  {
    Socket a(fd1);
    Socket b(fd2);
    a = std::move(b);
    CHECK(IsFdClosed(fd1));
    CHECK(!IsFdClosed(fd2));
    CHECK(!b.Valid());
    CHECK(a.Valid());
    CHECK(a.Fd() == fd2);
  }
  CHECK(IsFdClosed(fd2));
}

void TestBindPortInUseAndErrors() {
  using te::net::InetAddress;
  using te::net::Socket;
  namespace sockets = te::net::sockets;

  int err = 0;
  Socket server1(sockets::CreateNonblocking(AF_INET, &err));
  CHECK(server1.Valid());
  CHECK(err == 0);

  // Invalid address fails non-fatally with EINVAL.
  InetAddress invalid_addr("not-an-ip", 12345);
  int invalid_err = 0;
  CHECK(!server1.BindAddress(invalid_addr, &invalid_err));
  CHECK(invalid_err == EINVAL);

  // Null sockaddr fails non-fatally with EINVAL.
  int null_err = 0;
  CHECK(!sockets::Bind(server1.Fd(), nullptr, &null_err));
  CHECK(null_err == EINVAL);
  CHECK(sockets::Connect(server1.Fd(), nullptr) == -1);
  CHECK(errno == EINVAL);

  // Ephemeral port bind & discovery.
  InetAddress ephemeral(0, true, false);
  CHECK(server1.BindAddress(ephemeral, &err));
  CHECK(err == 0);
  const InetAddress local = server1.LocalAddress();
  CHECK(local.Valid());
  CHECK(local.Family() == AF_INET);
  CHECK(local.ToIp() == "127.0.0.1");
  CHECK(local.Port() != 0);

  // Second socket binding same port without SO_REUSEADDR/SO_REUSEPORT fails non-fatally.
  Socket server2(sockets::CreateNonblockingOrDie(AF_INET));
  int dup_err = 0;
  CHECK(!server2.BindAddress(local, &dup_err));
  CHECK(dup_err == EADDRINUSE);

  // Listen on invalid fd fails non-fatally.
  Socket bad(-1);
  int listen_err = 0;
  CHECK(!bad.Listen(SOMAXCONN, &listen_err));
  CHECK(listen_err == EBADF);
}

void TestSocketOptions() {
  using te::net::Socket;
  namespace sockets = te::net::sockets;

  Socket sock(sockets::CreateNonblockingOrDie(AF_INET));
  CHECK(sock.SetReuseAddr(true));
  CHECK(GetIntSockOpt(sock.Fd(), SOL_SOCKET, SO_REUSEADDR) != 0);
  CHECK(sock.SetReuseAddr(false));
  CHECK(GetIntSockOpt(sock.Fd(), SOL_SOCKET, SO_REUSEADDR) == 0);

  CHECK(sock.SetReusePort(true));
#ifdef SO_REUSEPORT
  CHECK(GetIntSockOpt(sock.Fd(), SOL_SOCKET, SO_REUSEPORT) != 0);
#endif

  CHECK(sock.SetTcpNoDelay(true));
  CHECK(GetIntSockOpt(sock.Fd(), IPPROTO_TCP, TCP_NODELAY) != 0);
  CHECK(sock.SetTcpNoDelay(false));
  CHECK(GetIntSockOpt(sock.Fd(), IPPROTO_TCP, TCP_NODELAY) == 0);

  CHECK(sock.SetKeepAlive(true));
  CHECK(GetIntSockOpt(sock.Fd(), SOL_SOCKET, SO_KEEPALIVE) != 0);
  CHECK(sock.SetKeepAlive(false));
  CHECK(GetIntSockOpt(sock.Fd(), SOL_SOCKET, SO_KEEPALIVE) == 0);

  CHECK(sock.SetRcvBuf(65536));
  CHECK(GetIntSockOpt(sock.Fd(), SOL_SOCKET, SO_RCVBUF) >= 65536);
  CHECK(sock.SetSndBuf(65536));
  CHECK(GetIntSockOpt(sock.Fd(), SOL_SOCKET, SO_SNDBUF) >= 65536);

  CHECK(!sock.SetRcvBuf(-1));
  CHECK(errno == EINVAL);
  CHECK(!sock.SetSndBuf(-1));
  CHECK(errno == EINVAL);
}

void TestLoopbackConnection(bool ipv6) {
  using te::net::InetAddress;
  using te::net::Socket;
  namespace sockets = te::net::sockets;

  const sa_family_t family = ipv6 ? AF_INET6 : AF_INET;
  int create_err = 0;
  const int listen_raw = sockets::CreateNonblocking(family, &create_err);
  if (listen_raw < 0) {
    if (ipv6 && (create_err == EAFNOSUPPORT || create_err == EPROTONOSUPPORT)) {
      std::cout << "Skipping IPv6 loopback test: family unavailable\n";
      return;
    }
    CHECK(listen_raw >= 0);
    return;
  }

  Socket listen_sock(listen_raw);
  CHECK(listen_sock.SetReuseAddr(true));

  InetAddress bind_addr(0, true, ipv6);
  int bind_err = 0;
  if (!listen_sock.BindAddress(bind_addr, &bind_err)) {
    if (ipv6 && (bind_err == EADDRNOTAVAIL || bind_err == EAFNOSUPPORT)) {
      std::cout << "Skipping IPv6 loopback test: bind unavailable\n";
      return;
    }
    CHECK(false);
    return;
  }

  int listen_err = 0;
  CHECK(listen_sock.Listen(SOMAXCONN, &listen_err));
  CHECK(listen_err == 0);

  const InetAddress server_addr = listen_sock.LocalAddress();
  CHECK(server_addr.Valid());
  CHECK(server_addr.Family() == family);
  CHECK(server_addr.Port() != 0);
  CHECK(server_addr.ToIp() == (ipv6 ? "::1" : "127.0.0.1"));

  // Non-blocking Accept with no pending connection returns EAGAIN/EWOULDBLOCK.
  InetAddress empty_peer;
  int accept_err = 0;
  CHECK(listen_sock.Accept(&empty_peer, &accept_err) == -1);
  CHECK(accept_err == EAGAIN || accept_err == EWOULDBLOCK);

  // Use exact sockaddr_in / sockaddr_in6 buffer when connecting to catch ASan over-reads.
  Socket client(sockets::CreateNonblockingOrDie(family));
  int conn_ret = -1;
  if (ipv6) {
    struct sockaddr_in6 exact6{};
    std::memcpy(&exact6, server_addr.GetSockAddr(), sizeof(exact6));
    conn_ret =
        sockets::Connect(client.Fd(), reinterpret_cast<const struct sockaddr*>(&exact6));
  } else {
    struct sockaddr_in exact4{};
    std::memcpy(&exact4, server_addr.GetSockAddr(), sizeof(exact4));
    conn_ret =
        sockets::Connect(client.Fd(), reinterpret_cast<const struct sockaddr*>(&exact4));
  }
  const int conn_errno = errno;
  CHECK(conn_ret == 0 || conn_errno == EINPROGRESS);

  CHECK(WaitForEvent(listen_sock.Fd(), POLLIN, 2000));
  InetAddress peer_addr;
  const int accepted_raw = listen_sock.Accept(&peer_addr, &accept_err);
  CHECK(accepted_raw >= 0);
  CHECK(accept_err == 0);
  Socket accepted(accepted_raw);
  CHECK(IsNonBlockingAndCloexec(accepted.Fd()));
  CHECK(peer_addr.Valid());
  CHECK(peer_addr.Family() == family);
  CHECK(peer_addr.ToIp() == (ipv6 ? "::1" : "127.0.0.1"));

  if (conn_ret != 0) {
    CHECK(WaitForEvent(client.Fd(), POLLOUT, 2000));
  }
  CHECK(sockets::GetSocketError(client.Fd()) == 0);
  CHECK(sockets::GetSocketError(accepted.Fd()) == 0);

  CHECK(!sockets::IsSelfConnect(client.Fd()));
  CHECK(!sockets::IsSelfConnect(accepted.Fd()));

  CHECK(client.PeerAddress().Port() == server_addr.Port());
  CHECK(accepted.PeerAddress().Port() == client.LocalAddress().Port());
  CHECK(accepted.LocalAddress().Port() == server_addr.Port());

  // Write -> Readv round trip.
  const char msg[] = "hello-f22";
  const ssize_t nwritten = sockets::Write(client.Fd(), msg, sizeof(msg) - 1);
  CHECK(nwritten == static_cast<ssize_t>(sizeof(msg) - 1));

  CHECK(WaitForEvent(accepted.Fd(), POLLIN, 2000));
  char part1[5] = {};
  char part2[16] = {};
  struct iovec iov[2]{};
  iov[0].iov_base = part1;
  iov[0].iov_len = sizeof(part1);
  iov[1].iov_base = part2;
  iov[1].iov_len = sizeof(part2);
  const ssize_t nread = sockets::Readv(accepted.Fd(), iov, 2);
  CHECK(nread == static_cast<ssize_t>(sizeof(msg) - 1));
  CHECK(std::string(part1, 5) == "hello");
  CHECK(std::string(part2, 4) == "-f22");

  // ShutdownWrite delivers EOF to peer.
  client.ShutdownWrite();
  CHECK(WaitForEvent(accepted.Fd(), POLLIN, 2000));
  char eof_buf[8] = {};
  CHECK(sockets::Read(accepted.Fd(), eof_buf, sizeof(eof_buf)) == 0);
}

}  // namespace

int main() {
  TestSockAddrLenAndFormatting();
  TestFlagsAndRaiiAndMove();
  TestBindPortInUseAndErrors();
  TestSocketOptions();
  TestLoopbackConnection(false);
  TestLoopbackConnection(true);

  if (failures != 0) {
    std::cerr << failures << " check(s) failed\n";
    return 1;
  }
  return 0;
}
