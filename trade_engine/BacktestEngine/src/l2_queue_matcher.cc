#include "l2_queue_matcher.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace backtest {
namespace {

__extension__ using Int128 = __int128;
__extension__ using UInt128 = unsigned __int128;

static_assert(sizeof(Int128) == 16);
static_assert(sizeof(UInt128) == 16);

trading::Qty ClampSumToQty(UInt128 sum) noexcept {
  const UInt128 max_qty = static_cast<UInt128>(
      std::numeric_limits<trading::Qty>::max());
  if (sum >= max_qty) {
    return std::numeric_limits<trading::Qty>::max();
  }
  return static_cast<trading::Qty>(sum);
}

double SanitizeRatio(double ratio) noexcept {
  if (std::isnan(ratio) || ratio <= 0.0) {
    return 0.0;
  }
  if (ratio > 1.0) {
    return 1.0;
  }
  return ratio;
}

}  // namespace

L2QueueMatcher::L2QueueMatcher(L2QueueConfig config) noexcept
    : config_(config) {
  config_.cancel_ahead_ratio = SanitizeRatio(config_.cancel_ahead_ratio);
}

trading::Qty L2QueueMatcher::ApplyCancelReduction(
    trading::Qty old_qty, trading::Qty new_qty, trading::Qty trade_qty,
    trading::Qty queue_ahead, double cancel_ahead_ratio) noexcept {
  const trading::Qty old_q = old_qty > 0 ? old_qty : 0;
  const trading::Qty new_q = new_qty > 0 ? new_qty : 0;
  const trading::Qty trade_q = trade_qty > 0 ? trade_qty : 0;
  const trading::Qty ahead = queue_ahead > 0 ? queue_ahead : 0;
  if (ahead == 0) {
    return 0;
  }
  const double ratio = SanitizeRatio(cancel_ahead_ratio);
  if (ratio <= 0.0) {
    return ahead;
  }

  Int128 delta_cancel =
      static_cast<Int128>(old_q) -
      static_cast<Int128>(new_q) -
      static_cast<Int128>(trade_q);
  if (delta_cancel <= 0) {
    return ahead;
  }
  UInt128 dc = static_cast<UInt128>(delta_cancel);

  const trading::Qty denom_q = std::max(old_q, ahead);
  if (denom_q <= 0) {
    return ahead;
  }
  UInt128 qa = static_cast<UInt128>(ahead);
  UInt128 denom =
      static_cast<UInt128>(denom_q);
  UInt128 product = dc * qa;

  UInt128 delta_ahead = 0;
  if (ratio == 1.0) {
    delta_ahead = product / denom;
  } else {
    const long double value = static_cast<long double>(ratio) *
                              static_cast<long double>(product) /
                              static_cast<long double>(denom);
    if (!(value > 0.0L)) {
      return ahead;
    }
    if (value >= static_cast<long double>(qa)) {
      delta_ahead = qa;
    } else {
      delta_ahead = static_cast<UInt128>(std::floor(value));
    }
  }
  if (delta_ahead >= qa) {
    return 0;
  }
  return ahead - static_cast<trading::Qty>(delta_ahead);
}

trading::Qty L2QueueMatcher::BookQtyAtPrice(
    const BookSnapshotEvent& book, trading::Side side,
    trading::Price price) noexcept {
  if (price <= 0) {
    return 0;
  }
  const auto& levels =
      side == trading::Side::kBuy ? book.bids : book.asks;
  const std::uint8_t raw_count =
      side == trading::Side::kBuy ? book.bid_count : book.ask_count;
  const std::size_t count = std::min<std::size_t>(
      static_cast<std::size_t>(raw_count), kMaxBookDepth);
  UInt128 sum = 0;
  for (std::size_t i = 0; i < count; ++i) {
    const BookLevel& level = levels[i];
    if (level.price == price && level.qty > 0) {
      sum += static_cast<UInt128>(level.qty);
    }
  }
  return ClampSumToQty(sum);
}

trading::Qty L2QueueMatcher::OwnQtyAhead(trading::SymbolId symbol,
                                         trading::Side side,
                                         trading::Price price) const noexcept {
  UInt128 sum = 0;
  for (const auto& entry : resting_) {
    const RestingL2Order& order = entry.second;
    if (order.symbol == symbol && order.side == side &&
        order.limit_price == price && order.leaves_qty > 0) {
      sum += static_cast<UInt128>(order.leaves_qty);
    }
  }
  return ClampSumToQty(sum);
}

std::vector<L2Fill> L2QueueMatcher::ProcessNewOrder(
    trading::OrderId order_id, trading::SymbolId symbol, trading::Side side,
    trading::OrderType order_type, trading::Price limit_price,
    trading::Qty qty, const BookSnapshotEvent& book,
    const PriceLimitBounds& bounds) {
  std::vector<L2Fill> fills;
  if (qty <= 0) {
    return fills;
  }
  if (symbol != book.symbol) {
    return fills;
  }
  if (side != trading::Side::kBuy && side != trading::Side::kSell) {
    return fills;
  }
  if (order_type != trading::OrderType::kLimit &&
      order_type != trading::OrderType::kMarket &&
      order_type != trading::OrderType::kIOC &&
      order_type != trading::OrderType::kFOK) {
    return fills;
  }
  if (resting_.find(order_id) != resting_.end()) {
    return fills;
  }
  if (order_type != trading::OrderType::kMarket && limit_price <= 0) {
    return fills;
  }

  const PriceLimitAction limit_action =
      CheckOrderPriceLimit(side, order_type, limit_price, bounds);
  if (limit_action == PriceLimitAction::kRejectOutOfLimit) {
    return fills;
  }

  const auto& opposite_levels =
      side == trading::Side::kBuy ? book.asks : book.bids;
  const std::uint8_t opposite_raw_count =
      side == trading::Side::kBuy ? book.ask_count : book.bid_count;
  const std::size_t opposite_count = std::min<std::size_t>(
      static_cast<std::size_t>(opposite_raw_count), kMaxBookDepth);

  const auto level_is_fillable = [&](const BookLevel& level) {
    if (level.price <= 0 || level.qty <= 0) {
      return false;
    }
    if (order_type != trading::OrderType::kMarket) {
      if (side == trading::Side::kBuy) {
        if (level.price > limit_price) {
          return false;
        }
      } else if (level.price < limit_price) {
        return false;
      }
    }
    return IsExecPriceWithinLimits(level.price, bounds);
  };

  if (order_type == trading::OrderType::kFOK) {
    trading::Qty available = 0;
    for (std::size_t i = 0; i < opposite_count && available < qty; ++i) {
      const BookLevel& level = opposite_levels[i];
      if (!level_is_fillable(level)) {
        continue;
      }
      const trading::Qty take = std::min(level.qty, qty - available);
      if (take > 0) {
        available += take;
      }
    }
    if (available < qty) {
      return fills;
    }
  }

  trading::Qty remaining = qty;
  for (std::size_t i = 0; i < opposite_count && remaining > 0; ++i) {
    const BookLevel& level = opposite_levels[i];
    if (!level_is_fillable(level)) {
      continue;
    }
    const trading::Qty take = std::min(remaining, level.qty);
    if (take <= 0) {
      continue;
    }
    L2Fill fill;
    fill.client_order_id = order_id;
    fill.fill_price = level.price;
    fill.fill_qty = take;
    fills.push_back(fill);
    remaining -= take;
  }

  if (remaining <= 0) {
    return fills;
  }
  // Market / IOC / FOK never rest a remainder.
  if (order_type != trading::OrderType::kLimit) {
    return fills;
  }

  const trading::Qty book_qty = BookQtyAtPrice(book, side, limit_price);
  const trading::Qty own_ahead = OwnQtyAhead(symbol, side, limit_price);
  RestingL2Order resting;
  resting.client_order_id = order_id;
  resting.symbol = symbol;
  resting.side = side;
  resting.limit_price = limit_price;
  resting.leaves_qty = remaining;
  resting.queue_ahead =
      ClampSumToQty(static_cast<UInt128>(book_qty) +
                    static_cast<UInt128>(own_ahead));
  resting.arrival_seq = next_arrival_seq_++;
  resting_.emplace(order_id, resting);
  return fills;
}

std::vector<L2Fill> L2QueueMatcher::OnTrade(const TradeTickEvent& trade) {
  std::vector<L2Fill> fills;
  if (trade.price <= 0 || trade.qty <= 0) {
    return fills;
  }

  auto& accumulated =
      trade_qty_since_snapshot_[{trade.symbol, trade.price}];
  accumulated = ClampSumToQty(
      static_cast<UInt128>(accumulated > 0 ? accumulated : 0) +
      static_cast<UInt128>(trade.qty));

  std::vector<RestingL2Order*> matching;
  for (auto& entry : resting_) {
    RestingL2Order& order = entry.second;
    if (order.symbol != trade.symbol || order.leaves_qty <= 0) {
      continue;
    }
    if (trade.aggressor_side.has_value() &&
        *trade.aggressor_side == order.side) {
      continue;
    }
    matching.push_back(&order);
  }
  std::sort(matching.begin(), matching.end(),
            [](const RestingL2Order* lhs, const RestingL2Order* rhs) {
              if (lhs->arrival_seq != rhs->arrival_seq) {
                return lhs->arrival_seq < rhs->arrival_seq;
              }
              return lhs->client_order_id < rhs->client_order_id;
            });

  std::vector<trading::OrderId> to_erase;
  for (RestingL2Order* order : matching) {
    if (order->leaves_qty <= 0) {
      continue;
    }
    const bool price_through =
        (order->side == trading::Side::kBuy &&
         trade.price < order->limit_price) ||
        (order->side == trading::Side::kSell &&
         trade.price > order->limit_price);
    if (price_through) {
      L2Fill fill;
      fill.client_order_id = order->client_order_id;
      fill.fill_price = order->limit_price;
      fill.fill_qty = order->leaves_qty;
      fills.push_back(fill);
      order->leaves_qty = 0;
      to_erase.push_back(order->client_order_id);
      continue;
    }
    if (trade.price != order->limit_price) {
      continue;
    }
    trading::Qty order_rem = trade.qty;
    if (order->queue_ahead > 0) {
      const trading::Qty consume =
          std::min(order_rem, order->queue_ahead);
      order->queue_ahead -= consume;
      order_rem -= consume;
    }
    if (order_rem <= 0 || order->queue_ahead > 0) {
      continue;
    }
    const trading::Qty fill_qty =
        std::min(order_rem, order->leaves_qty);
    if (fill_qty <= 0) {
      continue;
    }
    L2Fill fill;
    fill.client_order_id = order->client_order_id;
    fill.fill_price = order->limit_price;
    fill.fill_qty = fill_qty;
    fills.push_back(fill);
    order->leaves_qty -= fill_qty;
    if (order->leaves_qty <= 0) {
      order->leaves_qty = 0;
      to_erase.push_back(order->client_order_id);
    }
  }
  for (trading::OrderId id : to_erase) {
    resting_.erase(id);
  }
  return fills;
}

void L2QueueMatcher::OnBookSnapshot(const BookSnapshotEvent& prev_book,
                                    const BookSnapshotEvent& new_book) {
  if (prev_book.symbol != new_book.symbol) {
    return;
  }
  const trading::SymbolId symbol = new_book.symbol;
  for (auto& entry : resting_) {
    RestingL2Order& order = entry.second;
    if (order.symbol != symbol) {
      continue;
    }
    const trading::Qty old_qty =
        BookQtyAtPrice(prev_book, order.side, order.limit_price);
    const trading::Qty new_qty =
        BookQtyAtPrice(new_book, order.side, order.limit_price);
    trading::Qty trade_qty = 0;
    const auto trade_it =
        trade_qty_since_snapshot_.find({order.symbol, order.limit_price});
    if (trade_it != trade_qty_since_snapshot_.end()) {
      trade_qty = trade_it->second;
    }
    order.queue_ahead = ApplyCancelReduction(
        old_qty, new_qty, trade_qty, order.queue_ahead,
        config_.cancel_ahead_ratio);
  }
  for (auto it = trade_qty_since_snapshot_.begin();
       it != trade_qty_since_snapshot_.end();) {
    if (it->first.first == symbol) {
      it = trade_qty_since_snapshot_.erase(it);
    } else {
      ++it;
    }
  }
}

const RestingL2Order* L2QueueMatcher::FindOrder(
    trading::OrderId order_id) const noexcept {
  const auto it = resting_.find(order_id);
  if (it == resting_.end()) {
    return nullptr;
  }
  return &it->second;
}

bool L2QueueMatcher::CancelOrder(trading::OrderId order_id) {
  const auto it = resting_.find(order_id);
  if (it == resting_.end()) {
    return false;
  }
  const RestingL2Order cancelled = it->second;
  resting_.erase(it);
  for (auto& entry : resting_) {
    RestingL2Order& other = entry.second;
    if (other.symbol == cancelled.symbol && other.side == cancelled.side &&
        other.limit_price == cancelled.limit_price &&
        other.arrival_seq > cancelled.arrival_seq) {
      const trading::Qty decrement =
          std::min(other.queue_ahead, cancelled.leaves_qty);
      other.queue_ahead -= decrement;
    }
  }
  return true;
}

}  // namespace backtest
