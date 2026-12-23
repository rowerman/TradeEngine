#include "riskgate/gateway/matchcore_event_adapter.h"

#include <variant>

namespace riskgate {

void MatchCoreEventAdapter::PublishMatchEvent(
    const trading::MatchEvent& event) {
  const trading::MatchEvent copied = event;
  published_events_.fetch_add(1, std::memory_order_relaxed);

  if (const auto* trade =
          std::get_if<trading::TradeEvent>(&copied)) {
    if (trade->aggressor_side != trading::Side::kBuy &&
        trade->aggressor_side != trading::Side::kSell) {
      failed_deliveries_.fetch_add(2, std::memory_order_relaxed);
      return;
    }

    const trading::Side maker_side =
        trade->aggressor_side == trading::Side::kBuy
            ? trading::Side::kSell
            : trading::Side::kBuy;
    const bool maker_routed =
        router_.EnqueueTrade(*trade, maker_side);
    const bool taker_routed =
        router_.EnqueueTrade(*trade, trade->aggressor_side);
    routed_deliveries_.fetch_add(
        static_cast<std::uint64_t>(maker_routed) +
            static_cast<std::uint64_t>(taker_routed),
        std::memory_order_relaxed);
    failed_deliveries_.fetch_add(
        static_cast<std::uint64_t>(!maker_routed) +
            static_cast<std::uint64_t>(!taker_routed),
        std::memory_order_relaxed);
    return;
  }

  if (router_.EnqueueOrderEvent(copied)) {
    routed_deliveries_.fetch_add(1, std::memory_order_relaxed);
  } else {
    failed_deliveries_.fetch_add(1, std::memory_order_relaxed);
  }
}

MatchCoreAdapterSession MatchCoreEventAdapter::Session() const noexcept {
  return {
      .published_events =
          published_events_.load(std::memory_order_relaxed),
      .routed_deliveries =
          routed_deliveries_.load(std::memory_order_relaxed),
      .failed_deliveries =
          failed_deliveries_.load(std::memory_order_relaxed),
  };
}

}  // namespace riskgate
