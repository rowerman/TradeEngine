#include "te/net/endian.h"
#include "te/net/inet_address.h"

#include <arpa/inet.h>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <netinet/in.h>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <type_traits>

namespace {

int failures = 0;

void Check(bool condition, const char* expression, int line) {
  if (!condition) {
    std::cerr << "line " << line << ": check failed: " << expression << '\n';
    ++failures;
  }
}

static_assert(std::is_copy_constructible_v<te::net::InetAddress>);
static_assert(std::is_copy_assignable_v<te::net::InetAddress>);
static_assert(std::is_trivially_copyable_v<te::net::InetAddress>);

void TestEndian() {
  using namespace te::net::sockets;

  const uint16_t vals16[] = {0, 0x1234, 0xFFFF};
  for (uint16_t v : vals16) {
    const uint16_t net = HostToNetwork16(v);
    Check(NetworkToHost16(net) == v, "NetworkToHost16(HostToNetwork16(v)) == v",
          __LINE__);
    Check(net == htons(v), "HostToNetwork16(v) == htons(v)", __LINE__);
    Check(NetworkToHost16(net) == ntohs(net),
          "NetworkToHost16(net) == ntohs(net)", __LINE__);
  }

  const uint32_t vals32[] = {0, 0x12345678U, 0xFFFFFFFFU};
  for (uint32_t v : vals32) {
    const uint32_t net = HostToNetwork32(v);
    Check(NetworkToHost32(net) == v, "NetworkToHost32(HostToNetwork32(v)) == v",
          __LINE__);
    Check(net == htonl(v), "HostToNetwork32(v) == htonl(v)", __LINE__);
    Check(NetworkToHost32(net) == ntohl(net),
          "NetworkToHost32(net) == ntohl(net)", __LINE__);
  }

  const uint64_t vals64[] = {0, 0x123456789ABCDEF0ULL, 0xFFFFFFFFFFFFFFFFULL};
  for (uint64_t v : vals64) {
    const uint64_t net = HostToNetwork64(v);
    Check(NetworkToHost64(net) == v, "NetworkToHost64(HostToNetwork64(v)) == v",
          __LINE__);
    const uint8_t* bytes = reinterpret_cast<const uint8_t*>(&net);
    if (v == 0x123456789ABCDEF0ULL) {
      Check(bytes[0] == 0x12 && bytes[1] == 0x34 && bytes[2] == 0x56 &&
                bytes[3] == 0x78 && bytes[4] == 0x9A && bytes[5] == 0xBC &&
                bytes[6] == 0xDE && bytes[7] == 0xF0,
            "HostToNetwork64 big-endian byte order", __LINE__);
    }
  }
}

}  // namespace

#define CHECK(expression) Check((expression), #expression, __LINE__)

int main() {
  using te::net::InetAddress;
  using te::net::sockets::HostToNetwork16;

  TestEndian();

  // IPv4 default (any, port 0)
  {
    const InetAddress addr;
    CHECK(addr.Valid());
    CHECK(addr.Family() == AF_INET);
    CHECK(addr.ToIp() == "0.0.0.0");
    CHECK(addr.Port() == 0);
    CHECK(addr.PortNetEndian() == 0);
    CHECK(addr.ToIpPort() == "0.0.0.0:0");
    CHECK(addr.GetSockAddrLen() == sizeof(struct sockaddr_in));
    CHECK(addr.GetSockAddr()->sa_family == AF_INET);
  }

  // IPv4 loopback
  {
    const InetAddress addr(1234, true, false);
    CHECK(addr.Valid());
    CHECK(addr.Family() == AF_INET);
    CHECK(addr.ToIp() == "127.0.0.1");
    CHECK(addr.Port() == 1234);
    CHECK(addr.ToPort() == 1234);
    CHECK(addr.PortNetEndian() == HostToNetwork16(1234));
    CHECK(addr.ToIpPort() == "127.0.0.1:1234");
    CHECK(addr.GetSockAddrLen() == sizeof(struct sockaddr_in));
  }

  // IPv4 specific IP + port
  {
    const InetAddress addr("192.0.2.42", 8080);
    CHECK(addr.Valid());
    CHECK(addr.Family() == AF_INET);
    CHECK(addr.ToIp() == "192.0.2.42");
    CHECK(addr.Port() == 8080);
    CHECK(addr.PortNetEndian() == HostToNetwork16(8080));
    CHECK(addr.ToIpPort() == "192.0.2.42:8080");
    CHECK(addr.GetSockAddrLen() == sizeof(struct sockaddr_in));
  }

  // IPv6 any
  {
    const InetAddress addr(443, false, true);
    CHECK(addr.Valid());
    CHECK(addr.Family() == AF_INET6);
    CHECK(addr.ToIp() == "::");
    CHECK(addr.Port() == 443);
    CHECK(addr.PortNetEndian() == HostToNetwork16(443));
    CHECK(addr.ToIpPort() == "[::]:443");
    CHECK(addr.GetSockAddrLen() == sizeof(struct sockaddr_in6));
  }

  // IPv6 loopback
  {
    const InetAddress addr(9090, true, true);
    CHECK(addr.Valid());
    CHECK(addr.Family() == AF_INET6);
    CHECK(addr.ToIp() == "::1");
    CHECK(addr.Port() == 9090);
    CHECK(addr.PortNetEndian() == HostToNetwork16(9090));
    CHECK(addr.ToIpPort() == "[::1]:9090");
    CHECK(addr.GetSockAddrLen() == sizeof(struct sockaddr_in6));
  }

  // IPv6 specific IP + port (both explicit ipv6=true and auto-detected ':')
  {
    const InetAddress addr1("2001:db8::1", 8443, true);
    CHECK(addr1.Valid());
    CHECK(addr1.Family() == AF_INET6);
    CHECK(addr1.ToIp() == "2001:db8::1");
    CHECK(addr1.Port() == 8443);
    CHECK(addr1.ToIpPort() == "[2001:db8::1]:8443");
    CHECK(addr1.GetSockAddrLen() == sizeof(struct sockaddr_in6));

    const InetAddress addr2("2001:db8::2", 65535);
    CHECK(addr2.Valid());
    CHECK(addr2.Family() == AF_INET6);
    CHECK(addr2.ToIp() == "2001:db8::2");
    CHECK(addr2.Port() == 65535);
    CHECK(addr2.ToIpPort() == "[2001:db8::2]:65535");
  }

  // SetScopeId and sockaddr_in/in6/storage constructors & setters
  {
    InetAddress addr6("fe80::1", 5000, true);
    addr6.SetScopeId(3);
    struct sockaddr_in6 raw6{};
    std::memcpy(&raw6, addr6.GetSockAddr(), sizeof(raw6));
    CHECK(raw6.sin6_scope_id == 3);

    const InetAddress from6(raw6);
    CHECK(from6.Family() == AF_INET6);
    CHECK(from6.ToIpPort() == "[fe80::1]:5000");

    InetAddress via_setter;
    via_setter.SetSockAddrInet6(raw6);
    CHECK(via_setter.Family() == AF_INET6);
    CHECK(via_setter.ToIpPort() == "[fe80::1]:5000");

    struct sockaddr_storage storage{};
    std::memcpy(&storage, addr6.GetSockAddr(), addr6.GetSockAddrLen());
    const InetAddress from_storage(storage);
    CHECK(from_storage.Family() == AF_INET6);
    CHECK(from_storage.ToIpPort() == "[fe80::1]:5000");

    struct sockaddr_in raw4{};
    raw4.sin_family = AF_INET;
    raw4.sin_port = HostToNetwork16(7000);
    CHECK(::inet_pton(AF_INET, "10.0.0.1", &raw4.sin_addr) == 1);
    const InetAddress from4(raw4);
    CHECK(from4.Family() == AF_INET);
    CHECK(from4.ToIpPort() == "10.0.0.1:7000");

    struct sockaddr_storage storage4{};
    std::memcpy(&storage4, &raw4, sizeof(raw4));
    InetAddress set4;
    set4.SetSockAddr(storage4);
    CHECK(set4.Family() == AF_INET);
    CHECK(set4.ToIpPort() == "10.0.0.1:7000");
    CHECK(set4.GetMutableSockAddr()->sa_family == AF_INET);

    // SetScopeId on IPv4 is a safe no-op
    set4.SetScopeId(99);
    CHECK(set4.ToIpPort() == "10.0.0.1:7000");
  }

  // Invalid IP strings (no crash/UB)
  {
    const InetAddress bad1("not-an-ip", 8080);
    CHECK(!bad1.Valid());
    CHECK(bad1.Family() == AF_UNSPEC);
    CHECK(bad1.ToIp().empty());
    CHECK(bad1.ToIpPort().empty());
    CHECK(bad1.Port() == 0);
    CHECK(bad1.GetSockAddrLen() == sizeof(struct sockaddr_storage));

    const InetAddress bad2("", 8080);
    CHECK(!bad2.Valid());
    CHECK(bad2.Family() == AF_UNSPEC);

    const InetAddress bad3("999.999.999.999", 8080);
    CHECK(!bad3.Valid());
    CHECK(bad3.Family() == AF_UNSPEC);

    const InetAddress bad4("2001:db8:::1", 8080, true);
    CHECK(!bad4.Valid());
    CHECK(bad4.Family() == AF_UNSPEC);

    const std::string_view embedded_nul("127.0.0.1\0garbage", 17);
    const InetAddress bad5(embedded_nul, 8080);
    CHECK(!bad5.Valid());
    CHECK(bad5.Family() == AF_UNSPEC);
  }

  // Resolve
  {
    CHECK(!InetAddress::Resolve("localhost", nullptr));
    CHECK(!InetAddress::Resolve("", nullptr));

    InetAddress empty_host(1234);
    CHECK(!InetAddress::Resolve("", &empty_host));

    const std::string_view embedded_nul("127.0.0.1\0x", 11);
    InetAddress nul_host(1234);
    CHECK(!InetAddress::Resolve(embedded_nul, &nul_host));

    InetAddress localhost(54321);
    CHECK(InetAddress::Resolve("localhost", &localhost));
    CHECK(localhost.Valid());
    CHECK(localhost.Port() == 54321);
    CHECK(localhost.ToIp() == "127.0.0.1" || localhost.ToIp() == "::1");

    InetAddress lit4(1111);
    CHECK(InetAddress::Resolve("127.0.0.1", &lit4, false));
    CHECK(lit4.Family() == AF_INET);
    CHECK(lit4.ToIp() == "127.0.0.1");
    CHECK(lit4.Port() == 1111);
    CHECK(lit4.ToIpPort() == "127.0.0.1:1111");

    InetAddress lit6(2222);
    CHECK(InetAddress::Resolve("::1", &lit6, true));
    CHECK(lit6.Family() == AF_INET6);
    CHECK(lit6.ToIp() == "::1");
    CHECK(lit6.Port() == 2222);
    CHECK(lit6.ToIpPort() == "[::1]:2222");

    // Cross-family literal resolution still succeeds and preserves port
    InetAddress lit6_from_pref4(3333);
    CHECK(InetAddress::Resolve("::1", &lit6_from_pref4, false));
    CHECK(lit6_from_pref4.Family() == AF_INET6);
    CHECK(lit6_from_pref4.ToIpPort() == "[::1]:3333");

    InetAddress lit4_from_pref6(4444);
    CHECK(InetAddress::Resolve("127.0.0.1", &lit4_from_pref6, true));
    CHECK(lit4_from_pref6.Family() == AF_INET);
    CHECK(lit4_from_pref6.ToIpPort() == "127.0.0.1:4444");
  }

  if (failures != 0) {
    std::cerr << failures << " check(s) failed\n";
    return 1;
  }
  return 0;
}
