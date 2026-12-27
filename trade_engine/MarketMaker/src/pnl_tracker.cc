#include "mm/pnl_tracker.h"

#include <algorithm>
#include <cmath>
#include <limits>

#include "trading_common/fixed_point.h"

namespace mm {
namespace {

__extension__ typedef __int128 WideInt;

constexpr std::uint64_t SaturatingAdd(std::uint64_t lhs,
                                      std::uint64_t rhs) noexcept {
  constexpr std::uint64_t kMax = std::numeric_limits<std::uint64_t>::max();
  return lhs > kMax - rhs ? kMax : lhs + rhs;
}

bool IsValidSide(trading::Side side) noexcept {
  const auto value = static_cast<std::uint8_t>(side);
  return value == static_cast<std::uint8_t>(trading::Side::kBuy) ||
         value == static_cast<std::uint8_t>(trading::Side::kSell);
}

bool IsValidRole(LiquidityRole role) noexcept {
  const auto value = static_cast<std::uint8_t>(role);
  return value == static_cast<std::uint8_t>(LiquidityRole::kMaker) ||
         value == static_cast<std::uint8_t>(LiquidityRole::kTaker);
}

}  // namespace

PositionAndPnlTracker::PositionAndPnlTracker(PnlFeeConfig fee_config) noexcept
    : fee_config_(fee_config) {}

void PositionAndPnlTracker::OnFill(trading::Side side, trading::Price price,
                                   trading::Qty qty, LiquidityRole role,
                                   double mid_price_at_fill) noexcept {
  if (qty <= 0 || price <= 0 || !IsValidSide(side) || !IsValidRole(role)) {
    return;
  }
  const double fill_price = trading::FromFixedPrice(price);
  if (!std::isfinite(fill_price) || fill_price <= 0.0) {
    return;
  }

  constexpr WideInt kQtyMax =
      static_cast<WideInt>(std::numeric_limits<trading::Qty>::max());
  constexpr WideInt kQtyMin =
      static_cast<WideInt>(std::numeric_limits<trading::Qty>::min());
  const bool is_buy = side == trading::Side::kBuy;
  const WideInt signed_qty =
      is_buy ? static_cast<WideInt>(qty) : -static_cast<WideInt>(qty);
  const WideInt new_position = static_cast<WideInt>(position_) + signed_qty;
  if (new_position > kQtyMax || new_position < kQtyMin) {
    return;
  }
  if (traded_volume_ > std::numeric_limits<trading::Qty>::max() - qty) {
    return;
  }

  const double notional = fill_price * static_cast<double>(qty);
  const double fee_bps = role == LiquidityRole::kMaker
                             ? fee_config_.maker_fee_bps
                             : fee_config_.taker_fee_bps;
  const double fee = notional * (fee_bps * 1e-4);
  const double role_fees =
      role == LiquidityRole::kMaker ? maker_fees_ : taker_fees_;
  if (!std::isfinite(fee) || !std::isfinite(role_fees + fee) ||
      !std::isfinite(total_fees_ + fee)) {
    return;
  }

  const trading::Qty old_position = position_;
  if (old_position == 0) {
    avg_entry_price_ = fill_price;
  } else if ((old_position > 0) == is_buy) {
    const double old_abs = std::fabs(static_cast<double>(old_position));
    const double new_abs = old_abs + static_cast<double>(qty);
    avg_entry_price_ =
        (old_abs * avg_entry_price_ + static_cast<double>(qty) * fill_price) /
        new_abs;
  } else {
    const WideInt old_position_wide = static_cast<WideInt>(old_position);
    const WideInt old_abs_wide =
        old_position_wide >= 0 ? old_position_wide : -old_position_wide;
    const WideInt qty_wide = static_cast<WideInt>(qty);
    const WideInt closed_wide =
        old_abs_wide < qty_wide ? old_abs_wide : qty_wide;
    const double closed_qty = static_cast<double>(closed_wide);
    if (old_position > 0) {
      realized_pnl_ += (fill_price - avg_entry_price_) * closed_qty;
    } else {
      realized_pnl_ += (avg_entry_price_ - fill_price) * closed_qty;
    }
    if (new_position == 0) {
      avg_entry_price_ = 0.0;
    } else if ((new_position > 0) != (old_position > 0)) {
      avg_entry_price_ = fill_price;
    }
  }
  position_ = static_cast<trading::Qty>(new_position);

  if (std::isfinite(mid_price_at_fill) && mid_price_at_fill > 0.0) {
    const double edge = is_buy ? (mid_price_at_fill - fill_price)
                               : (fill_price - mid_price_at_fill);
    const double edge_pnl = edge * static_cast<double>(qty);
    if (std::isfinite(edge_pnl) && std::isfinite(spread_capture_ + edge_pnl)) {
      spread_capture_ += edge_pnl;
    }
  }

  if (role == LiquidityRole::kMaker) {
    maker_fees_ += fee;
  } else {
    taker_fees_ += fee;
  }
  total_fees_ += fee;
  traded_volume_ += qty;
  ++fill_count_;
}

void PositionAndPnlTracker::OnFill(const FillRecord& fill) noexcept {
  OnFill(fill.side, fill.price, fill.qty, fill.role, fill.mid_price_at_fill);
}

void PositionAndPnlTracker::OnMarkPrice(double mark_price_yuan) noexcept {
  if (!std::isfinite(mark_price_yuan) || mark_price_yuan <= 0.0) {
    return;
  }
  mark_price_ = mark_price_yuan;
}

void PositionAndPnlTracker::OnMarkPrice(trading::Price mark_price) noexcept {
  if (mark_price <= 0) {
    return;
  }
  OnMarkPrice(trading::FromFixedPrice(mark_price));
}

void PositionAndPnlTracker::OnQuoteState(bool is_quoting,
                                         std::uint64_t now_ns) noexcept {
  if (!has_quote_state_) {
    has_quote_state_ = true;
    last_quote_state_ = is_quoting;
    last_quote_ts_ns_ = now_ns;
    return;
  }
  if (now_ns < last_quote_ts_ns_) {
    return;
  }
  const std::uint64_t dt = now_ns - last_quote_ts_ns_;
  total_observed_ns_ = SaturatingAdd(total_observed_ns_, dt);
  if (last_quote_state_) {
    quote_uptime_ns_ = SaturatingAdd(quote_uptime_ns_, dt);
  }
  last_quote_state_ = is_quoting;
  last_quote_ts_ns_ = now_ns;
}

void PositionAndPnlTracker::Reset() noexcept {
  position_ = 0;
  avg_entry_price_ = 0.0;
  realized_pnl_ = 0.0;
  total_fees_ = 0.0;
  maker_fees_ = 0.0;
  taker_fees_ = 0.0;
  spread_capture_ = 0.0;
  mark_price_ = 0.0;
  fill_count_ = 0;
  traded_volume_ = 0;
  quote_uptime_ns_ = 0;
  total_observed_ns_ = 0;
  last_quote_ts_ns_ = 0;
  last_quote_state_ = false;
  has_quote_state_ = false;
}

double PositionAndPnlTracker::UnrealizedPnl() const noexcept {
  if (position_ == 0 || mark_price_ <= 0.0) {
    return 0.0;
  }
  const double unrealized =
      (mark_price_ - avg_entry_price_) * static_cast<double>(position_);
  return std::isfinite(unrealized) ? unrealized : 0.0;
}

double PositionAndPnlTracker::ComputeUptimeRatio() const noexcept {
  if (total_observed_ns_ == 0) {
    return 0.0;
  }
  const double ratio = static_cast<double>(quote_uptime_ns_) /
                       static_cast<double>(total_observed_ns_);
  return std::clamp(ratio, 0.0, 1.0);
}

PnlSnapshot PositionAndPnlTracker::snapshot() const noexcept {
  PnlSnapshot snapshot;
  snapshot.position = position_;
  snapshot.avg_entry_price = avg_entry_price_;
  snapshot.realized_pnl = realized_pnl_;
  snapshot.unrealized_pnl = UnrealizedPnl();
  snapshot.total_fees = total_fees_;
  snapshot.maker_fees = maker_fees_;
  snapshot.taker_fees = taker_fees_;
  snapshot.gross_pnl = snapshot.realized_pnl + snapshot.unrealized_pnl;
  snapshot.net_pnl = snapshot.gross_pnl - snapshot.total_fees;
  snapshot.spread_capture = spread_capture_;
  snapshot.inventory_mtm = snapshot.gross_pnl - snapshot.spread_capture;
  snapshot.mark_price = mark_price_;
  snapshot.fill_count = fill_count_;
  snapshot.traded_volume = traded_volume_;
  snapshot.quote_uptime_ns = quote_uptime_ns_;
  snapshot.total_observed_ns = total_observed_ns_;
  snapshot.uptime_ratio = ComputeUptimeRatio();
  return snapshot;
}

double PositionAndPnlTracker::net_pnl() const noexcept {
  return realized_pnl_ + UnrealizedPnl() - total_fees_;
}

double PositionAndPnlTracker::uptime_ratio() const noexcept {
  return ComputeUptimeRatio();
}

}  // namespace mm
