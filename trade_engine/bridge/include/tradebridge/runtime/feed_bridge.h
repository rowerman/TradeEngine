#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>

#include "feedhub/bus/broadcast_ring_buffer.h"
#include "matchcore/engine/egress_router.h"
#include "trading_common/events.h"

namespace tradebridge {

inline constexpr std::size_t kFeedBridgeBusCapacity = 65'536;
using FeedBus = feedhub::BroadcastRingBuffer<
    trading::MarketFeedFrame, kFeedBridgeBusCapacity>;

enum class FeedBridgeMode : std::uint8_t {
  kInProcess,
  kLoopbackTcp,
  kLoopbackUdp,
};

struct FeedTelemetryHooks {
  void* context{nullptr};
  void (*on_event)(void* context){nullptr};
  void (*on_backpressure)(void* context){nullptr};
  void (*on_queue_depth)(void* context, std::size_t depth){nullptr};
};

struct FeedBridgeOptions {
  FeedBridgeMode mode{FeedBridgeMode::kInProcess};
  FeedTelemetryHooks telemetry_hooks{};
};

struct FeedBridgeStats {
  FeedBridgeMode mode{FeedBridgeMode::kInProcess};
  std::uint64_t published_frames{0};
  std::uint64_t network_bytes_sent{0};
  std::uint64_t network_bytes_received{0};
  std::uint64_t decoded_frames{0};
  std::uint64_t unsupported_frames{0};
  std::uint64_t invalid_frames{0};
  std::uint64_t send_failures{0};
  std::uint64_t receive_failures{0};
};

// 将 Egress 行情帧送入 FeedHub 广播总线，支持进程内及本地回环回放。
class FeedBridge final : public matchcore::MarketFeedSink {
 public:
  explicit FeedBridge(FeedBus& output,
                      FeedBridgeOptions options = {});
  ~FeedBridge() override;

  FeedBridge(const FeedBridge&) = delete;
  FeedBridge& operator=(const FeedBridge&) = delete;
  FeedBridge(FeedBridge&&) = delete;
  FeedBridge& operator=(FeedBridge&&) = delete;

  // 打开回放传输；进程内模式无需额外资源。
  [[nodiscard]] bool Start();

  // 停止接收新帧，等待网络接收线程排空后关闭。
  void Close();

  [[nodiscard]] bool IsStarted() const noexcept;
  [[nodiscard]] bool IsClosed() const noexcept;

  void PublishMarketFeed(
      const trading::MarketFeedFrame& frame) override;

  [[nodiscard]] FeedBridgeStats Stats() const noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace tradebridge
