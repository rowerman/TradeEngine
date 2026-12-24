#pragma once

#include "te/net/base/copyable.h"

#include <cstdint>
#include <netinet/in.h>
#include <string>
#include <string_view>
#include <sys/socket.h>

namespace te::net {

class InetAddress : public Copyable {
 public:
  explicit InetAddress(uint16_t port = 0, bool loopback_only = false,
                       bool ipv6 = false) noexcept;

  InetAddress(std::string_view ip, uint16_t port, bool ipv6 = false);

  explicit InetAddress(const struct sockaddr_in& addr) noexcept;
  explicit InetAddress(const struct sockaddr_in6& addr) noexcept;
  explicit InetAddress(const struct sockaddr_storage& addr) noexcept;

  sa_family_t Family() const noexcept { return addr_.ss_family; }
  bool Valid() const noexcept {
    return addr_.ss_family == AF_INET || addr_.ss_family == AF_INET6;
  }

  std::string ToIp() const;
  std::string ToIpPort() const;
  uint16_t Port() const noexcept;
  uint16_t ToPort() const noexcept { return Port(); }
  uint16_t PortNetEndian() const noexcept;

  const struct sockaddr* GetSockAddr() const noexcept {
    return reinterpret_cast<const struct sockaddr*>(&addr_);
  }
  struct sockaddr* GetMutableSockAddr() noexcept {
    return reinterpret_cast<struct sockaddr*>(&addr_);
  }
  socklen_t GetSockAddrLen() const noexcept;

  void SetSockAddrInet6(const struct sockaddr_in6& addr6) noexcept;
  void SetSockAddr(const struct sockaddr_storage& addr) noexcept;
  void SetScopeId(uint32_t scope_id) noexcept;

  static bool Resolve(std::string_view hostname, InetAddress* result,
                      bool prefer_ipv6 = false);

 private:
  struct sockaddr_storage addr_{};
};

}  // namespace te::net
