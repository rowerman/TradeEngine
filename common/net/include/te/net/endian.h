#pragma once

#include <cstdint>
#include <endian.h>

namespace te::net::sockets {

inline uint64_t HostToNetwork64(uint64_t host64) noexcept {
  return htobe64(host64);
}

inline uint32_t HostToNetwork32(uint32_t host32) noexcept {
  return htobe32(host32);
}

inline uint16_t HostToNetwork16(uint16_t host16) noexcept {
  return htobe16(host16);
}

inline uint64_t NetworkToHost64(uint64_t net64) noexcept {
  return be64toh(net64);
}

inline uint32_t NetworkToHost32(uint32_t net32) noexcept {
  return be32toh(net32);
}

inline uint16_t NetworkToHost16(uint16_t net16) noexcept {
  return be16toh(net16);
}

}  // namespace te::net::sockets
