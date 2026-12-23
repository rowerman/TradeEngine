#include "matchcore/auction/call_auction.h"

#include <algorithm>
#include <vector>

namespace matchcore::detail {

namespace {

struct AuctionLevel {
  trading::Price price{0};
  trading::Qty qty{0};
};

[[nodiscard]] std::uint64_t ValueDistance(
    trading::Price lhs, trading::Price rhs) noexcept {
  if (lhs >= rhs) {
    return static_cast<std::uint64_t>(lhs) -
           static_cast<std::uint64_t>(rhs);
  }
  return static_cast<std::uint64_t>(rhs) -
         static_cast<std::uint64_t>(lhs);
}

}  // namespace

std::optional<CallAuctionPricing> CalculateCallAuctionPricing(
    std::span<const trading::L2LevelDelta> bids,
    std::span<const trading::L2LevelDelta> asks,
    trading::Price reference_price) {
  std::vector<AuctionLevel> buy_levels;
  std::vector<AuctionLevel> sell_levels;
  std::vector<trading::Price> candidates;
  buy_levels.reserve(bids.size());
  sell_levels.reserve(asks.size());
  candidates.reserve(bids.size() + asks.size());

  for (const auto& bid : bids) {
    if (bid.price > 0 && bid.new_total_qty > 0) {
      buy_levels.push_back(
          {.price = bid.price, .qty = bid.new_total_qty});
      candidates.push_back(bid.price);
    }
  }
  for (const auto& ask : asks) {
    if (ask.price > 0 && ask.new_total_qty > 0) {
      sell_levels.push_back(
          {.price = ask.price, .qty = ask.new_total_qty});
      candidates.push_back(ask.price);
    }
  }
  if (buy_levels.empty() || sell_levels.empty()) {
    return std::nullopt;
  }

  std::sort(buy_levels.begin(), buy_levels.end(),
            [](const AuctionLevel& lhs, const AuctionLevel& rhs) {
              return lhs.price > rhs.price;
            });
  std::sort(sell_levels.begin(), sell_levels.end(),
            [](const AuctionLevel& lhs, const AuctionLevel& rhs) {
              return lhs.price < rhs.price;
            });
  std::sort(candidates.begin(), candidates.end());
  candidates.erase(
      std::unique(candidates.begin(), candidates.end()),
      candidates.end());

  trading::Qty demand = 0;
  for (const auto& level : buy_levels) {
    demand += level.qty;
  }

  std::optional<CallAuctionPricing> best;
  std::uint64_t best_imbalance = 0;
  std::uint64_t best_distance = 0;
  std::size_t buy_tail = buy_levels.size();
  std::size_t sell_index = 0;
  trading::Qty supply = 0;

  // 候选价升序扫描，累计可买量递减、累计可卖量递增。
  for (const trading::Price candidate : candidates) {
    while (buy_tail > 0 &&
           buy_levels[buy_tail - 1].price < candidate) {
      demand -= buy_levels[buy_tail - 1].qty;
      --buy_tail;
    }
    while (sell_index < sell_levels.size() &&
           sell_levels[sell_index].price <= candidate) {
      supply += sell_levels[sell_index].qty;
      ++sell_index;
    }

    const trading::Qty executable = std::min(demand, supply);
    if (executable == 0) {
      continue;
    }
    const std::uint64_t imbalance = ValueDistance(demand, supply);
    const std::uint64_t distance =
        ValueDistance(candidate, reference_price);
    const bool better =
        !best.has_value() ||
        executable > best->executable_qty ||
        (executable == best->executable_qty &&
         (imbalance < best_imbalance ||
          (imbalance == best_imbalance &&
           (distance < best_distance ||
            (distance == best_distance &&
             candidate < best->price)))));
    if (better) {
      best = CallAuctionPricing{
          .price = candidate,
          .executable_qty = executable,
      };
      best_imbalance = imbalance;
      best_distance = distance;
    }
  }
  return best;
}

}  // namespace matchcore::detail
