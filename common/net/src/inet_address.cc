#include "te/net/inet_address.h"

#include "te/net/endian.h"

#include <arpa/inet.h>
#include <cstring>
#include <netdb.h>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>

namespace te::net {

InetAddress::InetAddress(uint16_t port, bool loopback_only,
                         bool ipv6) noexcept {
  addr_ = {};
  if (ipv6) {
    struct sockaddr_in6 addr6{};
    addr6.sin6_family = AF_INET6;
    addr6.sin6_addr = loopback_only ? in6addr_loopback : in6addr_any;
    addr6.sin6_port = sockets::HostToNetwork16(port);
    std::memcpy(&addr_, &addr6, sizeof(addr6));
  } else {
    struct sockaddr_in addr4{};
    addr4.sin_family = AF_INET;
    const uint32_t ip = loopback_only ? INADDR_LOOPBACK : INADDR_ANY;
    addr4.sin_addr.s_addr = sockets::HostToNetwork32(ip);
    addr4.sin_port = sockets::HostToNetwork16(port);
    std::memcpy(&addr_, &addr4, sizeof(addr4));
  }
}

InetAddress::InetAddress(std::string_view ip, uint16_t port, bool ipv6) {
  addr_ = {};
  if (ip.empty() || ip.find('\0') != std::string_view::npos) {
    return;
  }

  const std::string ip_str(ip);
  if (ipv6 || ip.find(':') != std::string_view::npos) {
    struct sockaddr_in6 addr6{};
    if (::inet_pton(AF_INET6, ip_str.c_str(), &addr6.sin6_addr) == 1) {
      addr6.sin6_family = AF_INET6;
      addr6.sin6_port = sockets::HostToNetwork16(port);
      std::memcpy(&addr_, &addr6, sizeof(addr6));
    }
  } else {
    struct sockaddr_in addr4{};
    if (::inet_pton(AF_INET, ip_str.c_str(), &addr4.sin_addr) == 1) {
      addr4.sin_family = AF_INET;
      addr4.sin_port = sockets::HostToNetwork16(port);
      std::memcpy(&addr_, &addr4, sizeof(addr4));
    }
  }
}

InetAddress::InetAddress(const struct sockaddr_in& addr) noexcept {
  addr_ = {};
  std::memcpy(&addr_, &addr, sizeof(addr));
}

InetAddress::InetAddress(const struct sockaddr_in6& addr) noexcept {
  addr_ = {};
  std::memcpy(&addr_, &addr, sizeof(addr));
}

InetAddress::InetAddress(const struct sockaddr_storage& addr) noexcept
    : addr_(addr) {}

std::string InetAddress::ToIp() const {
  if (addr_.ss_family == AF_INET) {
    struct sockaddr_in addr4{};
    std::memcpy(&addr4, &addr_, sizeof(addr4));
    char buf[INET_ADDRSTRLEN] = {};
    if (::inet_ntop(AF_INET, &addr4.sin_addr, buf, sizeof(buf)) != nullptr) {
      return std::string(buf);
    }
    return {};
  }
  if (addr_.ss_family == AF_INET6) {
    struct sockaddr_in6 addr6{};
    std::memcpy(&addr6, &addr_, sizeof(addr6));
    char buf[INET6_ADDRSTRLEN] = {};
    if (::inet_ntop(AF_INET6, &addr6.sin6_addr, buf, sizeof(buf)) != nullptr) {
      return std::string(buf);
    }
    return {};
  }
  return {};
}

std::string InetAddress::ToIpPort() const {
  if (addr_.ss_family == AF_INET) {
    std::string result = ToIp();
    if (result.empty()) {
      return {};
    }
    result.push_back(':');
    result += std::to_string(Port());
    return result;
  }
  if (addr_.ss_family == AF_INET6) {
    std::string ip = ToIp();
    if (ip.empty()) {
      return {};
    }
    std::string result;
    result.reserve(ip.size() + 8);
    result.push_back('[');
    result += ip;
    result += "]:";
    result += std::to_string(Port());
    return result;
  }
  return {};
}

uint16_t InetAddress::Port() const noexcept {
  return sockets::NetworkToHost16(PortNetEndian());
}

uint16_t InetAddress::PortNetEndian() const noexcept {
  if (addr_.ss_family == AF_INET) {
    struct sockaddr_in addr4{};
    std::memcpy(&addr4, &addr_, sizeof(addr4));
    return addr4.sin_port;
  }
  if (addr_.ss_family == AF_INET6) {
    struct sockaddr_in6 addr6{};
    std::memcpy(&addr6, &addr_, sizeof(addr6));
    return addr6.sin6_port;
  }
  return 0;
}

socklen_t InetAddress::GetSockAddrLen() const noexcept {
  if (addr_.ss_family == AF_INET) {
    return static_cast<socklen_t>(sizeof(struct sockaddr_in));
  }
  if (addr_.ss_family == AF_INET6) {
    return static_cast<socklen_t>(sizeof(struct sockaddr_in6));
  }
  return static_cast<socklen_t>(sizeof(struct sockaddr_storage));
}

void InetAddress::SetSockAddrInet6(const struct sockaddr_in6& addr6) noexcept {
  addr_ = {};
  std::memcpy(&addr_, &addr6, sizeof(addr6));
}

void InetAddress::SetSockAddr(const struct sockaddr_storage& addr) noexcept {
  addr_ = addr;
}

void InetAddress::SetScopeId(uint32_t scope_id) noexcept {
  if (addr_.ss_family == AF_INET6) {
    struct sockaddr_in6 addr6{};
    std::memcpy(&addr6, &addr_, sizeof(addr6));
    addr6.sin6_scope_id = scope_id;
    std::memcpy(&addr_, &addr6, sizeof(addr6));
  }
}

bool InetAddress::Resolve(std::string_view hostname, InetAddress* result,
                          bool prefer_ipv6) {
  if (result == nullptr || hostname.empty() ||
      hostname.find('\0') != std::string_view::npos) {
    return false;
  }

  const std::string host_str(hostname);
  struct addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;

  struct addrinfo* res = nullptr;
  if (::getaddrinfo(host_str.c_str(), nullptr, &hints, &res) != 0 ||
      res == nullptr) {
    return false;
  }

  const int preferred_family = prefer_ipv6 ? AF_INET6 : AF_INET;
  const struct addrinfo* chosen = nullptr;
  const struct addrinfo* fallback = nullptr;
  for (const struct addrinfo* p = res; p != nullptr; p = p->ai_next) {
    const bool valid_v4 =
        p->ai_family == AF_INET && p->ai_addr != nullptr &&
        p->ai_addrlen >= sizeof(struct sockaddr_in);
    const bool valid_v6 =
        p->ai_family == AF_INET6 && p->ai_addr != nullptr &&
        p->ai_addrlen >= sizeof(struct sockaddr_in6);
    if (!valid_v4 && !valid_v6) {
      continue;
    }
    if (p->ai_family == preferred_family) {
      chosen = p;
      break;
    }
    if (fallback == nullptr) {
      fallback = p;
    }
  }
  if (chosen == nullptr) {
    chosen = fallback;
  }

  bool ok = false;
  if (chosen != nullptr) {
    const uint16_t saved_port = result->PortNetEndian();
    if (chosen->ai_family == AF_INET &&
        chosen->ai_addrlen >= sizeof(struct sockaddr_in)) {
      struct sockaddr_in addr4{};
      std::memcpy(&addr4, chosen->ai_addr, sizeof(addr4));
      addr4.sin_port = saved_port;
      struct sockaddr_storage storage{};
      std::memcpy(&storage, &addr4, sizeof(addr4));
      result->SetSockAddr(storage);
      ok = true;
    } else if (chosen->ai_family == AF_INET6 &&
               chosen->ai_addrlen >= sizeof(struct sockaddr_in6)) {
      struct sockaddr_in6 addr6{};
      std::memcpy(&addr6, chosen->ai_addr, sizeof(addr6));
      addr6.sin6_port = saved_port;
      result->SetSockAddrInet6(addr6);
      ok = true;
    }
  }

  ::freeaddrinfo(res);
  return ok;
}

}  // namespace te::net
