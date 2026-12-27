#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "gateway/protocol/wire_frame.h"
#include "mm/transport.h"

namespace mm {

struct LiveGatewayTransportStats {
  std::uint64_t order_frames_received{0};
  std::uint64_t order_frames_sent{0};
  std::uint64_t market_data_frames_received{0};
  std::uint64_t order_bytes_received{0};
  std::uint64_t order_bytes_sent{0};
  std::uint64_t market_data_bytes_received{0};
  std::uint64_t protocol_decode_errors{0};
  std::uint64_t connect_errors{0};
  std::uint64_t tx_backpressure_events{0};
};

// Non-blocking POSIX TCP transport for the order channel and an optional
// market-data channel. Frames are encoded/decoded with gateway::wire only; no
// gateway server or match-engine component is required.
//
// OnConnected/OnDisconnected reflect the order-channel link state. A peer
// close, socket error, or malformed frame drops the corresponding connection
// (partial RX data is discarded); the order session's outbound sequence is
// preserved across reconnects so a re-logon continues the logical session.
class LiveGatewayTransport final : public IStrategyTransport {
 public:
  static constexpr std::size_t kMaxRxBufferBytes = 1U << 20;
  static constexpr std::size_t kMaxTxBufferBytes = 4U << 20;

  LiveGatewayTransport(std::string order_host, std::uint16_t order_port);
  LiveGatewayTransport(std::string order_host, std::uint16_t order_port,
                       std::string md_host, std::uint16_t md_port);
  ~LiveGatewayTransport() override;

  LiveGatewayTransport(const LiveGatewayTransport&) = delete;
  LiveGatewayTransport& operator=(const LiveGatewayTransport&) = delete;
  LiveGatewayTransport(LiveGatewayTransport&&) = delete;
  LiveGatewayTransport& operator=(LiveGatewayTransport&&) = delete;

  void SetListener(IStrategyEventListener* listener) noexcept;

  bool ConnectOrder();
  bool ConnectMarketData();
  void DisconnectOrder();
  void DisconnectMarketData();
  bool ReconnectOrder();

  [[nodiscard]] bool IsOrderConnected() const noexcept;
  [[nodiscard]] bool IsMarketDataConnected() const noexcept;
  [[nodiscard]] LiveGatewayTransportStats stats() const noexcept {
    return stats_;
  }
  [[nodiscard]] std::uint64_t order_tx_sequence() const noexcept {
    return order_tx_sequence_;
  }

  bool SendLogon(const gateway::wire::LogonMessage& message) override;
  bool SendHeartbeat(const gateway::wire::HeartbeatMessage& message) override;
  bool SendTestRequest(
      const gateway::wire::TestRequestMessage& message) override;
  bool SendResendRequest(
      const gateway::wire::ResendRequestMessage& message) override;
  bool SendNewOrder(const gateway::wire::NewOrderMessage& message) override;
  bool SendCancelOrder(
      const gateway::wire::CancelOrderMessage& message) override;

  std::size_t Poll(std::size_t max_events) override;
  [[nodiscard]] bool IsConnected() const noexcept override;

 private:
  enum class ChannelState : std::uint8_t {
    kDisconnected,
    kConnecting,
    kConnected,
  };

  struct Channel {
    Channel() = default;
    Channel(std::string h, std::uint16_t p) : host(std::move(h)), port(p) {}

    std::string host;
    std::uint16_t port{0};
    int fd{-1};
    ChannelState state{ChannelState::kDisconnected};
    bool pending_close{false};
    std::vector<std::byte> rx;
    std::size_t rx_offset{0};
    std::vector<std::byte> tx;
    std::size_t tx_offset{0};
  };

  bool ConnectChannel(Channel& channel, bool is_order);
  void UpdateChannelConnect(Channel& channel, bool is_order);
  void CloseChannel(Channel& channel, bool notify_order_event);
  bool FlushChannel(Channel& channel, bool is_order);
  bool ReadChannel(Channel& channel, bool is_order);
  void ProcessOrderRx(std::size_t max_events, std::size_t& dispatched);
  void ProcessMarketDataRx(std::size_t max_events, std::size_t& dispatched);
  bool SendOrderMessage(const gateway::wire::OrderMessage& message);
  bool QueueOrderFrame(const gateway::wire::EncodedFrame& frame);

  Channel order_;
  Channel market_data_;
  IStrategyEventListener* listener_{nullptr};
  std::uint64_t order_tx_sequence_{0};
  LiveGatewayTransportStats stats_{};
};

}  // namespace mm
