#pragma once

#include <cstdint>

namespace tradebridge {

enum class TransportTag : std::uint8_t {
  InProc = 0,
  ShmBus = 1,
};

// 编译期传输能力描述；ShmBus 在事件总线落地前保持占位状态。
template <TransportTag Tag>
struct TransportTraits;

template <>
struct TransportTraits<TransportTag::InProc> {
  static constexpr bool kImplemented = true;

  template <typename InProcTransport, typename ShmBusTransport>
  using transport_type = InProcTransport;
};

template <>
struct TransportTraits<TransportTag::ShmBus> {
  static constexpr bool kImplemented = false;

  template <typename InProcTransport, typename ShmBusTransport>
  using transport_type = ShmBusTransport;
};

// 按部署拓扑选择进程内或共享内存总线实现。
template <TransportTag Tag, typename InProcTransport,
          typename ShmBusTransport>
using TransportFor =
    typename TransportTraits<Tag>::template transport_type<
        InProcTransport, ShmBusTransport>;

}  // namespace tradebridge
