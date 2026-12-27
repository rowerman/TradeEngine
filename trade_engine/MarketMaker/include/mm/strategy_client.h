#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <variant>
#include <vector>

#include "common_ds/spsc_ring_buffer.h"
#include "gateway/protocol/md_wire.h"
#include "gateway/protocol/order_wire.h"
#include "mm/transport.h"
#include "trading_common/types.h"

namespace mm {

enum class StrategyInboundKind : std::uint8_t {
  kConnected = 0,
  kDisconnected,
  kMarketData,
  kOrderMessage,
};

using StrategyInboundPayload =
    std::variant<std::monostate, gateway::wire::MarketDataMessage,
                 gateway::wire::OrderMessage>;

// Lock-free handoff unit from the I/O thread to the strategy shard loop.
struct StrategyInboundEvent {
  StrategyInboundKind kind{StrategyInboundKind::kConnected};
  std::uint64_t sequence{0};
  std::uint64_t recv_time_ns{0};
  StrategyInboundPayload payload{};
};

enum class StrategyOutboundKind : std::uint8_t {
  kLogon = 0,
  kHeartbeat,
  kTestRequest,
  kResendRequest,
  kNewOrder,
  kCancelOrder,
  kSubscribe,
};

using StrategyOutboundPayload =
    std::variant<std::monostate, gateway::wire::LogonMessage,
                 gateway::wire::HeartbeatMessage,
                 gateway::wire::TestRequestMessage,
                 gateway::wire::ResendRequestMessage,
                 gateway::wire::NewOrderMessage,
                 gateway::wire::CancelOrderMessage, trading::SymbolId>;

// Lock-free handoff unit from the strategy shard loop to the I/O thread.
struct StrategyOutboundCommand {
  StrategyOutboundKind kind{StrategyOutboundKind::kLogon};
  StrategyOutboundPayload payload{};
};

enum class ClientSessionState : std::uint8_t {
  kStopped = 0,
  kStarting,   // I/O thread running, waiting for connection
  kConnected,  // link up, logon not yet confirmed
  // Logon frame sent locally (no peer ack wait).
  kLoggedOn,
  kStopping,
};

struct StrategyClientConfig {
  std::uint64_t session_id{0};
  std::uint32_t heartbeat_interval_ms{1000};
  std::array<char, gateway::wire::kCredentialBytes> username{};
  std::array<char, gateway::wire::kCredentialBytes> password{};
  std::vector<trading::SymbolId> subscribe_symbols;
  std::size_t io_poll_batch{64};
  // common_ds::SpscRingBuffer has a compile-time power-of-two capacity;
  // StrategyClient fixes the ring at kQueueCapacity (4096). Values here must
  // be a power of two in [2, kQueueCapacity] and are validated on Start().
  std::size_t queue_capacity{4096};
};

struct StrategyClientStats {
  std::uint64_t inbound_enqueued{0};
  std::uint64_t inbound_dropped{0};
  std::uint64_t inbound_processed{0};
  std::uint64_t outbound_enqueued{0};
  std::uint64_t outbound_dropped{0};
  std::uint64_t outbound_sent{0};
  std::uint64_t outbound_send_failed{0};
  std::uint64_t heartbeats_sent{0};
  std::uint64_t polls{0};
};

// Decouples a single-threaded strategy shard loop from an IStrategyTransport
// via two lock-free SPSC rings.
//
// Threading contract:
// - The I/O thread is the only caller of transport Poll()/Send*() and the
//   only consumer of outbound_queue_ / producer of inbound_queue_.
// - The strategy thread is the producer of outbound_queue_ and consumer of
//   inbound_queue_ (via DrainInbound()).
// - The transport must dispatch Poll() callbacks to this object (it exposes
//   IStrategyEventListener for that purpose).
class StrategyClient final : public IStrategyEventListener {
 public:
  static constexpr std::size_t kQueueCapacity = 4096;
  using SubscribeCallback = std::function<bool(trading::SymbolId)>;
  using InboundQueue =
      common_ds::SpscRingBuffer<StrategyInboundEvent, kQueueCapacity>;
  using OutboundQueue =
      common_ds::SpscRingBuffer<StrategyOutboundCommand, kQueueCapacity>;

  StrategyClient(StrategyClientConfig config, IStrategyTransport& transport,
                 SubscribeCallback on_subscribe = {});
  ~StrategyClient() override;

  StrategyClient(const StrategyClient&) = delete;
  StrategyClient& operator=(const StrategyClient&) = delete;
  StrategyClient(StrategyClient&&) = delete;
  StrategyClient& operator=(StrategyClient&&) = delete;

  bool Start();
  void Stop() noexcept;

  [[nodiscard]] bool IsRunning() const noexcept;
  [[nodiscard]] ClientSessionState state() const noexcept;
  [[nodiscard]] StrategyClientStats stats() const noexcept;

  // Strategy-thread side.
  std::size_t DrainInbound(IStrategyEventListener& listener,
                           std::size_t max_events = 256);

  bool SubmitLogon(const gateway::wire::LogonMessage& message);
  bool SubmitHeartbeat(const gateway::wire::HeartbeatMessage& message);
  bool SubmitTestRequest(const gateway::wire::TestRequestMessage& message);
  bool SubmitResendRequest(const gateway::wire::ResendRequestMessage& message);
  bool SubmitNewOrder(const gateway::wire::NewOrderMessage& message);
  bool SubmitCancelOrder(const gateway::wire::CancelOrderMessage& message);
  bool SubmitSubscribe(trading::SymbolId symbol_id);

  void OnMarketData(const gateway::wire::MarketDataMessage& message,
                    std::uint64_t sequence) override;
  void OnOrderMessage(const gateway::wire::OrderMessage& message,
                      std::uint64_t sequence) override;

 private:
  void IoLoop() noexcept;
  void PushInboundEvent(StrategyInboundEvent&& event) noexcept;
  bool EnqueueOutbound(StrategyOutboundCommand&& command);
  std::size_t DrainOutbound(std::uint64_t now_ns,
                            std::size_t max_commands = 0) noexcept;
  void DispatchOutbound(const StrategyOutboundCommand& command,
                        std::uint64_t now_ns) noexcept;
  bool SendConfiguredLogon(std::uint64_t now_ns) noexcept;
  bool InvokeSubscribe(trading::SymbolId symbol_id) noexcept;
  void SetStateIfRunning(ClientSessionState next) noexcept;
  void ClearQueues() noexcept;
  static std::uint64_t NowNs() noexcept;

  StrategyClientConfig config_;
  IStrategyTransport& transport_;
  SubscribeCallback on_subscribe_;

  std::unique_ptr<InboundQueue> inbound_queue_;
  std::unique_ptr<OutboundQueue> outbound_queue_;

  std::mutex lifecycle_mutex_;
  std::atomic<std::thread::id> io_thread_id_{};
  std::atomic<bool> running_{false};
  std::atomic<ClientSessionState> state_{ClientSessionState::kStopped};
  std::thread io_thread_;

  // Touched only by the I/O thread after Start().
  std::uint64_t last_heartbeat_ns_{0};

  std::atomic<std::uint64_t> inbound_enqueued_{0};
  std::atomic<std::uint64_t> inbound_dropped_{0};
  std::atomic<std::uint64_t> inbound_processed_{0};
  std::atomic<std::uint64_t> outbound_enqueued_{0};
  std::atomic<std::uint64_t> outbound_dropped_{0};
  std::atomic<std::uint64_t> outbound_sent_{0};
  std::atomic<std::uint64_t> outbound_send_failed_{0};
  std::atomic<std::uint64_t> heartbeats_sent_{0};
  std::atomic<std::uint64_t> polls_{0};
};

}  // namespace mm
