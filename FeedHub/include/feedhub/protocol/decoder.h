#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <concepts>
#include <cstddef>
#include <functional>
#include <span>

#include "feedhub/protocol/wire_format.h"

namespace feedhub {

// 解码连续完整帧；返回已消费字节数，半包和首个非法帧保留在输入中。
template <std::invocable<const RawTickWire&> OnMsg>
[[nodiscard]] inline std::size_t DecodeBatch(
    std::span<const std::byte> buf,
    OnMsg&& on_msg) {
  constexpr std::size_t kFrameSize = sizeof(RawTickWire);
  std::array<std::byte, kFrameSize> frame_bytes{};
  std::size_t consumed = 0;

  while (buf.size() - consumed >= kFrameSize) {
    std::copy_n(buf.begin() + static_cast<std::ptrdiff_t>(consumed),
                kFrameSize, frame_bytes.begin());
    RawTickWire wire = std::bit_cast<RawTickWire>(frame_bytes);
    wire.magic = FromBigEndian(wire.magic);
    wire.symbol_id = FromBigEndian(wire.symbol_id);
    wire.seq_num = FromBigEndian(wire.seq_num);
    wire.timestamp_ns = FromBigEndian(wire.timestamp_ns);
    wire.price = FromBigEndian(wire.price);
    wire.qty = FromBigEndian(wire.qty);

    if (wire.magic != kRawTickMagic) {
      break;
    }
    std::invoke(on_msg, wire);
    consumed += kFrameSize;
  }
  return consumed;
}

}  // namespace feedhub

