#pragma once

#include <cstdint>

#include "trading_common/types.h"

namespace mm {

enum class LiquidityRole : std::uint8_t {
  kMaker = 0,
  kTaker = 1,
};

struct PnlFeeConfig {
  // bps of fill notional; negative maker_fee_bps represents a rebate.
  double maker_fee_bps{0.0};
  double taker_fee_bps{2.0};
};

struct FillRecord {
  trading::Side side{trading::Side::kBuy};
  trading::Price price{0};
  trading::Qty qty{0};
  LiquidityRole role{LiquidityRole::kMaker};
  // Reference mid in yuan; <= 0 or non-finite skips spread-capture accounting.
  double mid_price_at_fill{0.0};
};

struct PnlSnapshot {
  trading::Qty position{0};            // signed: >0 long, <0 short
  double avg_entry_price{0.0};         // yuan; 0.0 when flat
  double realized_pnl{0.0};            // gross realized PnL in yuan
  double unrealized_pnl{0.0};          // MTM vs mark_price in yuan
  double total_fees{0.0};              // maker + taker fees (negative = rebate)
  double maker_fees{0.0};
  double taker_fees{0.0};
  double gross_pnl{0.0};               // realized_pnl + unrealized_pnl
  double net_pnl{0.0};                 // gross_pnl - total_fees
  double spread_capture{0.0};          // cumulative edge vs fill mid
  double inventory_mtm{0.0};           // gross_pnl - spread_capture
  double mark_price{0.0};              // yuan
  std::uint64_t fill_count{0};
  trading::Qty traded_volume{0};       // cumulative |qty|
  std::uint64_t quote_uptime_ns{0};
  std::uint64_t total_observed_ns{0};
  double uptime_ratio{0.0};
};

// Single-threaded, deterministic, allocation-free tracker for signed
// inventory, realized/unrealized PnL, maker/taker fees and quoting uptime.
// All timestamps are supplied by the caller.
class PositionAndPnlTracker {
 public:
  explicit PositionAndPnlTracker(PnlFeeConfig fee_config = {}) noexcept;

  // Fills with qty <= 0, price <= 0, invalid side/role, non-finite price
  // conversion, non-finite fee, or that would overflow signed position or
  // traded volume are ignored without mutating any state.
  void OnFill(trading::Side side, trading::Price price, trading::Qty qty,
              LiquidityRole role = LiquidityRole::kMaker,
              double mid_price_at_fill = 0.0) noexcept;
  void OnFill(const FillRecord& fill) noexcept;

  // Ignores non-finite or non-positive marks.
  void OnMarkPrice(double mark_price_yuan) noexcept;
  void OnMarkPrice(trading::Price mark_price) noexcept;

  // First call establishes a baseline without accruing elapsed time.
  // Out-of-order timestamps (< last) are ignored without rolling the clock
  // backward or changing the last quoted state.
  void OnQuoteState(bool is_quoting, std::uint64_t now_ns) noexcept;

  void Reset() noexcept;

  [[nodiscard]] PnlSnapshot snapshot() const noexcept;
  [[nodiscard]] trading::Qty position() const noexcept { return position_; }
  [[nodiscard]] double avg_entry_price() const noexcept {
    return avg_entry_price_;
  }
  [[nodiscard]] double net_pnl() const noexcept;
  [[nodiscard]] double total_fees() const noexcept { return total_fees_; }
  [[nodiscard]] double uptime_ratio() const noexcept;
  [[nodiscard]] const PnlFeeConfig& fee_config() const noexcept {
    return fee_config_;
  }

 private:
  [[nodiscard]] double UnrealizedPnl() const noexcept;
  [[nodiscard]] double ComputeUptimeRatio() const noexcept;

  PnlFeeConfig fee_config_;
  trading::Qty position_{0};
  double avg_entry_price_{0.0};
  double realized_pnl_{0.0};
  double total_fees_{0.0};
  double maker_fees_{0.0};
  double taker_fees_{0.0};
  double spread_capture_{0.0};
  double mark_price_{0.0};
  std::uint64_t fill_count_{0};
  trading::Qty traded_volume_{0};
  std::uint64_t quote_uptime_ns_{0};
  std::uint64_t total_observed_ns_{0};
  std::uint64_t last_quote_ts_ns_{0};
  bool last_quote_state_{false};
  bool has_quote_state_{false};
};

}  // namespace mm
