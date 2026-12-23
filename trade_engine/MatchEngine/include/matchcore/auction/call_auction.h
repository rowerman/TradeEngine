#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "matchcore/book/order_book.h"

namespace matchcore {

// 集合竞价执行结果；没有可成交价格时价格为空、成交量为零。
struct CallAuctionResult {
  std::optional<trading::Price> equilibrium_price;
  trading::Qty executed_qty{0};
};

namespace detail {

struct CallAuctionPricing {
  trading::Price price{0};
  trading::Qty executable_qty{0};
};

// 从按最佳价格优先排列的买卖档位计算唯一平衡价及最大可成交量。
[[nodiscard]] std::optional<CallAuctionPricing>
CalculateCallAuctionPricing(
    std::span<const trading::L2LevelDelta> bids,
    std::span<const trading::L2LevelDelta> asks,
    trading::Price reference_price);

}  // namespace detail

// 计算集合竞价唯一平衡价；没有可成交价格时返回空。
template <std::size_t OrderCapacity, typename NodeAllocator,
          PriceLevelLayout LevelLayout>
[[nodiscard]] std::optional<trading::Price>
ComputeEquilibriumPrice(
    const OrderBook<OrderCapacity, NodeAllocator, LevelLayout>& book,
    trading::Price reference_price) {
  const auto bids =
      book.ExportL2Snapshot(trading::Side::kBuy);
  const auto asks =
      book.ExportL2Snapshot(trading::Side::kSell);
  const auto pricing = detail::CalculateCallAuctionPricing(
      bids, asks, reference_price);
  if (!pricing.has_value()) {
    return std::nullopt;
  }
  return pricing->price;
}

// 计算平衡价并以统一价格撮合；剩余限价单留在原订单簿中。
template <std::size_t OrderCapacity, typename NodeAllocator,
          PriceLevelLayout LevelLayout, MatchOutputSink EventSink>
CallAuctionResult ExecuteCallAuction(
    OrderBook<OrderCapacity, NodeAllocator, LevelLayout>& book,
    trading::Price reference_price, EventSink& out,
    std::uint64_t timestamp_ns = 0) {
  const auto bids =
      book.ExportL2Snapshot(trading::Side::kBuy);
  const auto asks =
      book.ExportL2Snapshot(trading::Side::kSell);
  const auto pricing = detail::CalculateCallAuctionPricing(
      bids, asks, reference_price);
  if (!pricing.has_value()) {
    return {};
  }

  const trading::Qty executed_qty = book.CrossCallAuction(
      pricing->price, timestamp_ns, out);
  if (executed_qty == 0) {
    return {};
  }
  return {
      .equilibrium_price = pricing->price,
      .executed_qty = executed_qty,
  };
}

}  // namespace matchcore
