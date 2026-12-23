#pragma once

#include <atomic>
#include <cstdint>

#include "matchcore/engine/egress_router.h"
#include "trading_common/events.h"

namespace riskgate {

// MatchCore 回报到账户分片的同步入口。
class MatchEventRouter {
 public:
  virtual ~MatchEventRouter() = default;

  [[nodiscard]] virtual bool EnqueueTrade(
      const trading::TradeEvent& event,
      trading::Side account_side) = 0;

  [[nodiscard]] virtual bool EnqueueOrderEvent(
      const trading::MatchEvent& event) = 0;
};

struct MatchCoreAdapterSession {
  std::uint64_t published_events{0};
  std::uint64_t routed_deliveries{0};
  std::uint64_t failed_deliveries{0};
};

// 将 Egress 回报复制并拆分到 maker/taker 或单边账户分片。
class MatchCoreEventAdapter final : public matchcore::MatchEventSink {
 public:
  explicit MatchCoreEventAdapter(MatchEventRouter& router)
      : router_(router) {}

  MatchCoreEventAdapter(const MatchCoreEventAdapter&) = delete;
  MatchCoreEventAdapter& operator=(const MatchCoreEventAdapter&) = delete;

  void PublishMatchEvent(const trading::MatchEvent& event) override;

  [[nodiscard]] MatchCoreAdapterSession Session() const noexcept;

 private:
  MatchEventRouter& router_;
  std::atomic<std::uint64_t> published_events_{0};
  std::atomic<std::uint64_t> routed_deliveries_{0};
  std::atomic<std::uint64_t> failed_deliveries_{0};
};

}  // namespace riskgate
