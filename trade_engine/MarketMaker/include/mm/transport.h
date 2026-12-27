#pragma once

#include <cstddef>
#include <cstdint>

#include "gateway/protocol/md_wire.h"
#include "gateway/protocol/order_wire.h"

namespace mm {

// Receives decoded market-data and order-channel messages plus link-state
// transitions. Default implementations are no-ops so callers only override
// what they care about.
class IStrategyEventListener {
 public:
  virtual ~IStrategyEventListener() = default;

  virtual void OnMarketData(
      const gateway::wire::MarketDataMessage& message,
      std::uint64_t sequence) {
    (void)message;
    (void)sequence;
  }

  // Covers ExecReportMessage, RejectMessage, HeartbeatMessage, LogonMessage,
  // TestRequestMessage, ResendRequestMessage, and echoed session messages.
  virtual void OnOrderMessage(
      const gateway::wire::OrderMessage& message,
      std::uint64_t sequence) {
    (void)message;
    (void)sequence;
  }

  virtual void OnConnected() {}

  virtual void OnDisconnected() {}
};

// Lightweight non-blocking dual-channel transport (market data / order
// channel) aligned with gateway::wire types.
//
// gateway::protocol has no open-orders snapshot query message: disconnect
// recovery is expected to use SendResendRequest() to replay missing exec
// reports plus cancel-all on reconnect. No snapshot-query hook is exposed.
class IStrategyTransport {
 public:
  virtual ~IStrategyTransport() = default;

  virtual bool SendLogon(
      const gateway::wire::LogonMessage& message) = 0;
  virtual bool SendHeartbeat(
      const gateway::wire::HeartbeatMessage& message) = 0;
  virtual bool SendTestRequest(
      const gateway::wire::TestRequestMessage& message) = 0;
  virtual bool SendResendRequest(
      const gateway::wire::ResendRequestMessage& message) = 0;
  virtual bool SendNewOrder(
      const gateway::wire::NewOrderMessage& message) = 0;
  virtual bool SendCancelOrder(
      const gateway::wire::CancelOrderMessage& message) = 0;

  // Dispatches at most max_events inbound messages to the registered
  // listener without blocking; returns the number of events dispatched.
  virtual std::size_t Poll(std::size_t max_events) = 0;

  [[nodiscard]] virtual bool IsConnected() const noexcept = 0;
};

}  // namespace mm
