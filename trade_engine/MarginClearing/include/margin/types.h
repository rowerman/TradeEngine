#pragma once

#include <cstdint>

#include "trading_common/fixed_point.h"
#include "trading_common/types.h"

namespace margin {

inline constexpr std::int64_t kClearingScale = 100'000'000;  // 1e8
inline constexpr std::int64_t kScaleConversionFactor =
    kClearingScale / trading::kPriceScale;  // 10'000
inline constexpr std::int64_t kBpsScale = 10'000;
static_assert(kClearingScale % trading::kPriceScale == 0);
static_assert(kScaleConversionFactor == 10'000);

using Price = std::int64_t;   // 1e8 scaled
using Amount = std::int64_t;  // 1e8 scaled
using Qty = std::int64_t;     // signed integer units (long > 0, short < 0)
using Bps = std::int64_t;     // basis points (10'000 = 100%)
using AccountId = trading::AccountId;
using SymbolId = trading::SymbolId;

__extension__ using Int128 = __int128;
__extension__ using UInt128 = unsigned __int128;
inline constexpr Int128 kInt128Max = static_cast<Int128>((~UInt128{0}) >> 1);
inline constexpr Int128 kInt128Min = -kInt128Max - 1;

enum class AssetClass : std::uint8_t {
  kPerpetual = 0,
  kFutures = 1,
  kMarginEquity = 2,
};

enum class MarginMode : std::uint8_t {
  kIsolated = 0,
  kCross = 1,
};

enum class SettlementCycleType : std::uint8_t {
  kTPlusZero = 0,
  kTPlusOne = 1,
};

// Linear forward contract specification.
struct InstrumentSpec {
  SymbolId symbol_id{0};
  AssetClass asset_class{AssetClass::kPerpetual};
  SettlementCycleType settlement_cycle{SettlementCycleType::kTPlusZero};
  Amount contract_multiplier{kClearingScale};  // 1e8 scaled, 1.0 = kClearingScale
  Qty qty_step{1};
  Price price_tick{1};
  Bps maker_fee_bps{0};
  Bps taker_fee_bps{0};
  bool is_linear{true};

  [[nodiscard]] constexpr bool IsValid() const noexcept {
    const bool valid_cycle_pair =
        ((asset_class == AssetClass::kPerpetual ||
          asset_class == AssetClass::kFutures) &&
         settlement_cycle == SettlementCycleType::kTPlusZero) ||
        (asset_class == AssetClass::kMarginEquity &&
         settlement_cycle == SettlementCycleType::kTPlusOne);
    return is_linear && contract_multiplier > 0 && qty_step > 0 &&
           price_tick > 0 && maker_fee_bps >= 0 &&
           maker_fee_bps < kBpsScale && taker_fee_bps >= 0 &&
           taker_fee_bps < kBpsScale && valid_cycle_pair;
  }
};

static_assert(sizeof(Int128) == 16);
static_assert(sizeof(UInt128) == 16);
static_assert(kInt128Max > 0);
static_assert(kInt128Min == -kInt128Max - 1);
static_assert(InstrumentSpec{}.IsValid());

}  // namespace margin
