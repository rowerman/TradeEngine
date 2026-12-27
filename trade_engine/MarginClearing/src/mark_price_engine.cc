#include "margin/mark_price_engine.h"

#include "margin/fixed_math.h"

namespace margin {
namespace {

[[nodiscard]] Int128 Min128(Int128 a, Int128 b) noexcept {
  return a < b ? a : b;
}

[[nodiscard]] Int128 Max128(Int128 a, Int128 b) noexcept {
  return a > b ? a : b;
}

[[nodiscard]] bool CheckedAdd128(Int128 a, Int128 b, Int128& out) noexcept {
  if (b > 0 && a > kInt128Max - b) {
    return false;
  }
  if (b < 0 && a < kInt128Min - b) {
    return false;
  }
  out = a + b;
  return true;
}

[[nodiscard]] Price Median(Price a, Price b, Price c) noexcept {
  const Price lo = a < b ? a : b;
  const Price hi = a < b ? b : a;
  if (c < lo) {
    return lo;
  }
  if (c > hi) {
    return hi;
  }
  return c;
}

[[nodiscard]] MarkPriceUpdate MakeError(MarkPriceStatus status) noexcept {
  MarkPriceUpdate update;
  update.status = status;
  return update;
}

}  // namespace

MarkPriceUpdate MarkPriceEngine::Update(Price index_price,
                                        Price last_price) noexcept {
  if (!config_.IsValid()) {
    return MakeError(MarkPriceStatus::kInvalidConfig);
  }
  if (index_price <= 0 || last_price <= 0) {
    return MakeError(MarkPriceStatus::kInvalidPrice);
  }

  Int128 max_basis = 0;
  {
    Int128 product = 0;
    if (!CheckedMul128(static_cast<Int128>(index_price),
                       static_cast<Int128>(config_.max_basis_bps), product)) {
      return MakeError(MarkPriceStatus::kOverflow);
    }
    max_basis = DivRoundDown(product, static_cast<Int128>(kBpsScale));
  }

  const Int128 raw_basis =
      static_cast<Int128>(last_price) - static_cast<Int128>(index_price);
  const Int128 clamped_raw = Min128(Max128(raw_basis, -max_basis), max_basis);

  Int128 new_ewma = 0;
  if (!initialized_) {
    new_ewma = clamped_raw;
  } else {
    Int128 weighted_raw = 0;
    Int128 weighted_prev = 0;
    if (!CheckedMul128(static_cast<Int128>(config_.ewma_alpha_bps), clamped_raw,
                       weighted_raw) ||
        !CheckedMul128(
            static_cast<Int128>(kBpsScale - config_.ewma_alpha_bps),
            static_cast<Int128>(ewma_basis_), weighted_prev)) {
      return MakeError(MarkPriceStatus::kOverflow);
    }
    Int128 weighted_sum = 0;
    if (!CheckedAdd128(weighted_raw, weighted_prev, weighted_sum)) {
      return MakeError(MarkPriceStatus::kOverflow);
    }
    // Integer division truncates toward zero, keeping symmetric noise drift
    // free.
    new_ewma = weighted_sum / static_cast<Int128>(kBpsScale);
  }

  Price next_ewma = 0;
  if (!CheckedNarrowToInt64(new_ewma, next_ewma)) {
    return MakeError(MarkPriceStatus::kOverflow);
  }

  const Int128 clamped_basis_128 =
      Min128(Max128(static_cast<Int128>(next_ewma), -max_basis), max_basis);
  Price clamped_basis = 0;
  if (!CheckedNarrowToInt64(clamped_basis_128, clamped_basis)) {
    return MakeError(MarkPriceStatus::kOverflow);
  }

  Int128 fair_128 = 0;
  if (!CheckedAdd128(static_cast<Int128>(index_price), clamped_basis_128,
                     fair_128)) {
    return MakeError(MarkPriceStatus::kOverflow);
  }
  Price fair_price = 0;
  if (!CheckedNarrowToInt64(fair_128, fair_price)) {
    return MakeError(MarkPriceStatus::kOverflow);
  }
  if (fair_price < 1) {
    fair_price = 1;
  }

  const Price mark_price = Median(index_price, last_price, fair_price);

  ewma_basis_ = next_ewma;
  last_mark_price_ = mark_price;
  last_index_price_ = index_price;
  initialized_ = true;

  MarkPriceUpdate update;
  update.status = MarkPriceStatus::kOk;
  update.mark_price = mark_price;
  update.index_price = index_price;
  update.last_price = last_price;
  update.ewma_basis = next_ewma;
  update.clamped_basis = clamped_basis;
  return update;
}

void MarkPriceEngine::Reset() noexcept {
  last_mark_price_ = 0;
  last_index_price_ = 0;
  ewma_basis_ = 0;
  initialized_ = false;
}

}  // namespace margin
