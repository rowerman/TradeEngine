#pragma once

#include <cstdint>
#include <map>
#include <utility>
#include <vector>

#include "backtest/events.h"
#include "backtest/fee_and_constraint.h"
#include "trading_common/types.h"

namespace backtest {

struct L2QueueConfig {
  // Clamped to [0.0, 1.0]; 0.0 is conservative (cancels never reduce
  // queue_ahead).
  double cancel_ahead_ratio{0.5};
};

struct L2Fill {
  trading::OrderId client_order_id{0};
  trading::Price fill_price{0};
  trading::Qty fill_qty{0};
};

struct RestingL2Order {
  trading::OrderId client_order_id{0};
  trading::SymbolId symbol{0};
  trading::Side side{trading::Side::kBuy};
  trading::Price limit_price{0};
  trading::Qty leaves_qty{0};
  trading::Qty queue_ahead{0};
  std::uint64_t arrival_seq{0};
};

class L2QueueMatcher {
 public:
  explicit L2QueueMatcher(L2QueueConfig config = {}) noexcept;

  const L2QueueConfig& Config() const noexcept { return config_; }

  // Handles kLimit, kMarket, kIOC and kFOK. Out-of-limit orders are rejected
  // without resting; market/IOC/FOK never rest a remainder; limit remainders
  // rest as Maker with queue_ahead = book_qty_at_px + own_qty_ahead_at_px.
  std::vector<L2Fill> ProcessNewOrder(trading::OrderId order_id,
                                      trading::SymbolId symbol,
                                      trading::Side side,
                                      trading::OrderType order_type,
                                      trading::Price limit_price,
                                      trading::Qty qty,
                                      const BookSnapshotEvent& book,
                                      const PriceLimitBounds& bounds = {});

  // Applies penetration full fills and same-price FIFO queue consumption in
  // deterministic (arrival_seq, client_order_id) order.
  std::vector<L2Fill> OnTrade(const TradeTickEvent& trade);

  // Applies the aggregated-L2 cancel estimate to resting orders of
  // new_book.symbol using trade volume accumulated since the previous
  // snapshot, then clears that accumulated trade volume for the symbol.
  void OnBookSnapshot(const BookSnapshotEvent& prev_book,
                      const BookSnapshotEvent& new_book);

  // Pure cancel-reduction formula:
  //   delta_cancel = max(0, old_qty - new_qty - trade_qty)
  //   denom = max(old_qty, queue_ahead)
  //   delta_ahead = floor(ratio * delta_cancel * queue_ahead / denom)
  //   queue_ahead = max(0, queue_ahead - delta_ahead)
  static trading::Qty ApplyCancelReduction(trading::Qty old_qty,
                                           trading::Qty new_qty,
                                           trading::Qty trade_qty,
                                           trading::Qty queue_ahead,
                                           double cancel_ahead_ratio) noexcept;

  const RestingL2Order* FindOrder(trading::OrderId order_id) const noexcept;
  bool CancelOrder(trading::OrderId order_id);

 private:
  static trading::Qty BookQtyAtPrice(const BookSnapshotEvent& book,
                                     trading::Side side,
                                     trading::Price price) noexcept;
  trading::Qty OwnQtyAhead(trading::SymbolId symbol, trading::Side side,
                           trading::Price price) const noexcept;

  L2QueueConfig config_{};
  std::map<trading::OrderId, RestingL2Order> resting_;
  std::map<std::pair<trading::SymbolId, trading::Price>, trading::Qty>
      trade_qty_since_snapshot_;
  std::uint64_t next_arrival_seq_{1};
};

inline trading::Qty ApplyCancelReduction(trading::Qty old_qty,
                                         trading::Qty new_qty,
                                         trading::Qty trade_qty,
                                         trading::Qty queue_ahead,
                                         double cancel_ahead_ratio) noexcept {
  return L2QueueMatcher::ApplyCancelReduction(old_qty, new_qty, trade_qty,
                                              queue_ahead,
                                              cancel_ahead_ratio);
}

}  // namespace backtest
