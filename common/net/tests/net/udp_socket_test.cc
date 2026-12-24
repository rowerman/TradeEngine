#include "te/net/inet_address.h"
#include "te/net/udp_socket.h"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <netinet/in.h>
#include <poll.h>
#include <string>
#include <sys/socket.h>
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

static_assert(!std::is_copy_constructible_v<te::net::UdpSocket>);
static_assert(!std::is_copy_assignable_v<te::net::UdpSocket>);
static_assert(std::is_move_constructible_v<te::net::UdpSocket>);
static_assert(std::is_move_assignable_v<te::net::UdpSocket>);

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

bool WaitReadable(int fd, int timeout_ms) {
  struct pollfd pfd{};
  pfd.fd = fd;
  pfd.events = POLLIN;
  const int ret = ::poll(&pfd, 1, timeout_ms);
  return ret > 0 && (pfd.revents & POLLIN) != 0;
}

int GetIntSockOpt(int fd, int level, int optname) {
  int val = -1;
  socklen_t len = static_cast<socklen_t>(sizeof(val));
  if (::getsockopt(fd, level, optname, &val, &len) < 0) {
    return -1;
  }
  return val;
}

void TestFlagsAndMoveAndRaii() {
  using te::net::UdpSocket;

  UdpSocket empty;
  CHECK(!empty.Valid());
  CHECK(empty.Fd() == -1);
  CHECK(!empty.LocalAddress().Valid());

  int raw_fd = -1;
  {
    int err = -1;
    UdpSocket sock = UdpSocket::Create(AF_INET, &err);
    CHECK(err == 0);
    CHECK(sock.Valid());
    raw_fd = sock.Fd();
    CHECK(raw_fd >= 0);
    CHECK(IsNonBlockingAndCloexec(raw_fd));

    // Destructor preserves errno.
    errno = ENOENT;
  }
  CHECK(errno == ENOENT);
  CHECK(IsFdClosed(raw_fd));

  // Explicit Close preserves errno and resets fd to -1.
  int close_fd = -1;
  {
    UdpSocket sock = UdpSocket::Create();
    CHECK(sock.Valid());
    close_fd = sock.Fd();
    errno = EPERM;
    sock.Close();
    CHECK(errno == EPERM);
    CHECK(!sock.Valid());
    CHECK(sock.Fd() == -1);
    CHECK(IsFdClosed(close_fd));
  }

  // Move construction.
  int moved_fd = -1;
  {
    UdpSocket a = UdpSocket::Create();
    moved_fd = a.Fd();
    UdpSocket b(std::move(a));
    CHECK(!a.Valid());
    CHECK(a.Fd() == -1);
    CHECK(b.Valid());
    CHECK(b.Fd() == moved_fd);
    CHECK(!IsFdClosed(moved_fd));
  }
  CHECK(IsFdClosed(moved_fd));

  // Move assignment closes prior fd and transfers ownership.
  UdpSocket a = UdpSocket::Create();
  UdpSocket b = UdpSocket::Create();
  const int fd1 = a.Fd();
  const int fd2 = b.Fd();
  a = std::move(b);
  CHECK(IsFdClosed(fd1));
  CHECK(!IsFdClosed(fd2));
  CHECK(!b.Valid());
  CHECK(a.Valid());
  CHECK(a.Fd() == fd2);

  // Self-move assignment safety.
  UdpSocket& alias = a;
  a = std::move(alias);
  CHECK(a.Valid());
  CHECK(a.Fd() == fd2);
  CHECK(!IsFdClosed(fd2));
}

void TestBindEphemeralAndPortInUse() {
  using te::net::InetAddress;
  using te::net::UdpSocket;

  UdpSocket s1 = UdpSocket::Create(AF_INET);
  CHECK(s1.Valid());

  InetAddress invalid("not-an-ip", 9000);
  int err = 0;
  CHECK(!s1.Bind(invalid, &err));
  CHECK(err == EINVAL);

  InetAddress ephemeral(0, true, false);
  CHECK(s1.Bind(ephemeral, &err));
  CHECK(err == 0);

  const InetAddress local = s1.LocalAddress();
  CHECK(local.Valid());
  CHECK(local.Family() == AF_INET);
  CHECK(local.ToIp() == "127.0.0.1");
  CHECK(local.Port() != 0);

  UdpSocket s2 = UdpSocket::Create(AF_INET);
  int dup_err = 0;
  CHECK(!s2.Bind(local, &dup_err));
  CHECK(dup_err == EADDRINUSE);

  // Invalid fd bind fails with EBADF.
  UdpSocket closed;
  int badf_err = 0;
  CHECK(!closed.Bind(ephemeral, &badf_err));
  CHECK(badf_err == EBADF);
}

void TestUnicastSendRecvAndEagain() {
  using te::net::InetAddress;
  using te::net::UdpSocket;

  UdpSocket receiver = UdpSocket::Create(AF_INET);
  UdpSocket sender = UdpSocket::Create(AF_INET);
  CHECK(receiver.Valid());
  CHECK(sender.Valid());

  CHECK(receiver.Bind(InetAddress(0, true, false)));
  CHECK(sender.Bind(InetAddress(0, true, false)));

  const InetAddress recv_addr = receiver.LocalAddress();
  const InetAddress send_addr = sender.LocalAddress();
  CHECK(recv_addr.Port() != 0);
  CHECK(send_addr.Port() != 0);

  // Non-blocking RecvFrom when empty returns EAGAIN/EWOULDBLOCK.
  char buf[256] = {};
  InetAddress peer;
  int err = 0;
  CHECK(receiver.RecvFrom(buf, sizeof(buf), &peer, &err) == -1);
  CHECK(err == EAGAIN || err == EWOULDBLOCK);

  // Round-trip 1: with peer_addr output.
  const std::string msg1 = "hello-udp-f24";
  int send_err = -1;
  const ssize_t sent1 =
      sender.SendTo(msg1.data(), msg1.size(), recv_addr, &send_err);
  CHECK(sent1 == static_cast<ssize_t>(msg1.size()));
  CHECK(send_err == 0);

  CHECK(WaitReadable(receiver.Fd(), 2000));
  int recv_err = -1;
  const ssize_t recvd1 = receiver.RecvFrom(buf, sizeof(buf), &peer, &recv_err);
  CHECK(recvd1 == static_cast<ssize_t>(msg1.size()));
  CHECK(recv_err == 0);
  CHECK(std::string(buf, static_cast<size_t>(recvd1)) == msg1);
  CHECK(peer.Valid());
  CHECK(peer.Family() == AF_INET);
  CHECK(peer.ToIp() == "127.0.0.1");
  CHECK(peer.Port() == send_addr.Port());

  // Round-trip 2: RecvFrom with peer_addr == nullptr.
  const std::string msg2 = "second-datagram";
  CHECK(sender.SendTo(msg2.data(), msg2.size(), recv_addr) ==
        static_cast<ssize_t>(msg2.size()));
  CHECK(WaitReadable(receiver.Fd(), 2000));
  std::memset(buf, 0, sizeof(buf));
  const ssize_t recvd2 = receiver.RecvFrom(buf, sizeof(buf), nullptr, &recv_err);
  CHECK(recvd2 == static_cast<ssize_t>(msg2.size()));
  CHECK(recv_err == 0);
  CHECK(std::string(buf, static_cast<size_t>(recvd2)) == msg2);
}

void TestSocketOptionsAndInvalidGuards() {
  using te::net::InetAddress;
  using te::net::UdpSocket;

  UdpSocket sock = UdpSocket::Create(AF_INET);
  CHECK(sock.Valid());

  CHECK(sock.SetReuseAddr(true));
  CHECK(GetIntSockOpt(sock.Fd(), SOL_SOCKET, SO_REUSEADDR) != 0);
  CHECK(sock.SetReuseAddr(false));
  CHECK(GetIntSockOpt(sock.Fd(), SOL_SOCKET, SO_REUSEADDR) == 0);

  CHECK(sock.SetReusePort(true));
#ifdef SO_REUSEPORT
  CHECK(GetIntSockOpt(sock.Fd(), SOL_SOCKET, SO_REUSEPORT) != 0);
#endif

  CHECK(sock.SetRcvBuf(65536));
  CHECK(GetIntSockOpt(sock.Fd(), SOL_SOCKET, SO_RCVBUF) >= 65536);
  CHECK(sock.SetSndBuf(65536));
  CHECK(GetIntSockOpt(sock.Fd(), SOL_SOCKET, SO_SNDBUF) >= 65536);
  CHECK(!sock.SetRcvBuf(-1));
  CHECK(errno == EINVAL);
  CHECK(!sock.SetSndBuf(-1));
  CHECK(errno == EINVAL);

  // Multicast TTL guards.
  CHECK(!sock.SetMulticastTtl(-1));
  CHECK(errno == EINVAL);
  CHECK(!sock.SetMulticastTtl(256));
  CHECK(errno == EINVAL);
  CHECK(sock.SetMulticastTtl(1));
  CHECK(GetIntSockOpt(sock.Fd(), IPPROTO_IP, IP_MULTICAST_TTL) == 1);

  CHECK(sock.SetMulticastLoop(true));
  CHECK(GetIntSockOpt(sock.Fd(), IPPROTO_IP, IP_MULTICAST_LOOP) != 0);
  CHECK(sock.SetMulticastLoop(false));
  CHECK(GetIntSockOpt(sock.Fd(), IPPROTO_IP, IP_MULTICAST_LOOP) == 0);

  // Multicast interface family guard.
  InetAddress v6_iface("::1", 0, true);
  CHECK(!sock.SetMulticastInterface(v6_iface));
  CHECK(errno == EINVAL);
  InetAddress invalid_addr("not-an-ip", 0);
  CHECK(!sock.SetMulticastInterface(invalid_addr));
  CHECK(errno == EINVAL);

  // Non-multicast group guards.
  InetAddress unicast_addr("127.0.0.1", 5000);
  CHECK(!sock.JoinMulticastGroup(unicast_addr));
  CHECK(errno == EINVAL);
  CHECK(!sock.LeaveMulticastGroup(unicast_addr));
  CHECK(errno == EINVAL);
  InetAddress v6_mcast("ff02::1", 5000, true);
  CHECK(!sock.JoinMulticastGroup(v6_mcast));
  CHECK(errno == EINVAL);
  CHECK(!sock.LeaveMulticastGroup(v6_mcast));
  CHECK(errno == EINVAL);

  // SendTo / RecvFrom invalid guards.
  int err = 0;
  CHECK(sock.SendTo("abc", 3, invalid_addr, &err) == -1);
  CHECK(err == EINVAL);
  CHECK(sock.SendTo(nullptr, 3, unicast_addr, &err) == -1);
  CHECK(err == EINVAL);
  CHECK(sock.RecvFrom(nullptr, 3, nullptr, &err) == -1);
  CHECK(err == EINVAL);
}

void TestLoopbackMulticast() {
  using te::net::InetAddress;
  using te::net::UdpSocket;

  const InetAddress loopback("127.0.0.1", 0);
  const std::string group_ip = "239.255.0.1";

  UdpSocket receiver = UdpSocket::Create(AF_INET);
  UdpSocket sender = UdpSocket::Create(AF_INET);
  CHECK(receiver.Valid());
  CHECK(sender.Valid());
  CHECK(receiver.SetReuseAddr(true));

  // Bind receiver to an ephemeral port on INADDR_ANY so multicast traffic is
  // delivered on loopback.
  if (!receiver.Bind(InetAddress(0, false, false))) {
    CHECK(false);
    return;
  }
  const uint16_t port = receiver.LocalAddress().Port();
  CHECK(port != 0);
  const InetAddress group_addr(group_ip, port);

  CHECK(sender.SetMulticastLoop(true));
  CHECK(sender.SetMulticastTtl(1));
  if (!sender.SetMulticastInterface(loopback)) {
    const int err = errno;
    if (err == ENODEV || err == EADDRNOTAVAIL || err == ENETUNREACH) {
      std::cout << "Skipping IPv4 multicast test: SetMulticastInterface errno="
                << err << '\n';
      return;
    }
    CHECK(false);
    return;
  }

  if (!receiver.JoinMulticastGroup(group_addr, loopback)) {
    const int err = errno;
    if (err == ENODEV || err == EADDRNOTAVAIL || err == ENETUNREACH) {
      std::cout << "Skipping IPv4 multicast test: JoinMulticastGroup errno="
                << err << '\n';
      return;
    }
    CHECK(false);
    return;
  }

  const std::string payload = "mcast-f24-ping";
  int send_err = 0;
  const ssize_t sent =
      sender.SendTo(payload.data(), payload.size(), group_addr, &send_err);
  CHECK(sent == static_cast<ssize_t>(payload.size()));
  CHECK(send_err == 0);

  CHECK(WaitReadable(receiver.Fd(), 2000));
  char buf[128] = {};
  InetAddress peer;
  int recv_err = 0;
  const ssize_t recvd = receiver.RecvFrom(buf, sizeof(buf), &peer, &recv_err);
  CHECK(recvd == static_cast<ssize_t>(payload.size()));
  CHECK(recv_err == 0);
  CHECK(std::string(buf, static_cast<size_t>(recvd)) == payload);
  CHECK(peer.Valid());
  CHECK(peer.Family() == AF_INET);

  CHECK(receiver.LeaveMulticastGroup(group_addr, loopback));
  std::cout << "IPv4 multicast loopback test: RAN and PASSED\n";
}

}  // namespace

int main() {
  TestFlagsAndMoveAndRaii();
  TestBindEphemeralAndPortInUse();
  TestUnicastSendRecvAndEagain();
  TestSocketOptionsAndInvalidGuards();
  TestLoopbackMulticast();

  if (failures != 0) {
    std::cerr << failures << " check(s) failed\n";
    return 1;
  }
  return 0;
}
