#include <gtest/gtest.h>

#include <cstdint>
#include <limits>

#include "backtest/fee_and_constraint.h"

namespace {

using backtest::CanFillAtLimit;
using backtest::CanOrderFillOnBar;
using backtest::CheckOrderPriceLimit;
using backtest::FeeBreakdown;
using backtest::FeeConfig;
using backtest::FeeModel;
using backtest::IsExecPriceWithinLimits;
using backtest::IsLimitDownSealed;
using backtest::IsLimitUpSealed;
using backtest::OrderFeeState;
using backtest::PriceLimitAction;
using backtest::PriceLimitBounds;
using trading::OrderType;
using trading::Price;
using trading::Qty;
using trading::Side;

TEST(FeeModelTest, DefaultConfigValues) {
  const FeeModel model;
  EXPECT_EQ(model.Config().commission_ppm, 250);
  EXPECT_EQ(model.Config().min_commission, 50'000);
  EXPECT_EQ(model.Config().stamp_tax_ppm, 500);
  EXPECT_EQ(model.Config().transfer_fee_ppm, 10);
  EXPECT_EQ(model.Config().rounding_unit, 100);
  EXPECT_EQ(backtest::kPpmScale, 1'000'000);
  EXPECT_EQ(backtest::kCurrencyFenUnit, 100);
}

TEST(FeeModelTest, OneBillionYuanTradeDoesNotOverflow) {
  // 100 yuan * 10,000,000 shares = 1,000,000,000 yuan notional.
  const FeeModel model;
  const Price fill_price = 1'000'000;  // 100.00 yuan
  const Qty fill_qty = 10'000'000;
  constexpr Price kNotional = 10'000'000'000'000;  // 1e9 yuan in fixed point

  {
    OrderFeeState state;
    FeeBreakdown out;
    ASSERT_TRUE(model.ComputeIncrementalFee(Side::kBuy, fill_price, fill_qty,
                                            &state, &out));
    EXPECT_EQ(out.notional, kNotional);
    EXPECT_EQ(out.commission, 2'500'000'000);  // 250,000.00 yuan
    EXPECT_EQ(out.stamp_tax, 0);
    EXPECT_EQ(out.transfer_fee, 100'000'000);  // 10,000.00 yuan
    EXPECT_EQ(out.TotalFee(), 2'600'000'000);
    EXPECT_EQ(state.cum_notional, kNotional);
    EXPECT_EQ(state.cum_commission_charged, 2'500'000'000);
    EXPECT_EQ(state.cum_stamp_tax_charged, 0);
    EXPECT_EQ(state.cum_transfer_fee_charged, 100'000'000);
    EXPECT_EQ(state.fill_count, 1U);
  }
  {
    OrderFeeState state;
    FeeBreakdown out;
    ASSERT_TRUE(model.ComputeIncrementalFee(Side::kSell, fill_price, fill_qty,
                                            &state, &out));
    EXPECT_EQ(out.notional, kNotional);
    EXPECT_EQ(out.commission, 2'500'000'000);
    EXPECT_EQ(out.stamp_tax, 5'000'000'000);  // 500,000.00 yuan
    EXPECT_EQ(out.transfer_fee, 100'000'000);
    EXPECT_EQ(out.TotalFee(), 7'600'000'000);
    EXPECT_EQ(state.cum_stamp_tax_charged, 5'000'000'000);
  }
}

TEST(FeeModelTest, TwoBillionYuanSellFitsInInt64Intermediates) {
  // 100 yuan * 20,000,000 shares = 2e9 yuan = 2e13 fixed-point notional.
  // Multiplying by stamp_tax_ppm (500) yields 1e16, which does NOT overflow
  // INT64_MAX (~9.22e18); 128-bit math still handles it safely.
  const FeeModel model;
  OrderFeeState state;
  FeeBreakdown out;
  ASSERT_TRUE(model.ComputeIncrementalFee(Side::kSell, 1'000'000, 20'000'000,
                                          &state, &out));
  EXPECT_EQ(out.notional, 20'000'000'000'000);
  EXPECT_EQ(out.commission, 5'000'000'000);    // 500,000.00 yuan
  EXPECT_EQ(out.stamp_tax, 10'000'000'000);    // 1,000,000.00 yuan
  EXPECT_EQ(out.transfer_fee, 200'000'000);    // 20,000.00 yuan
  EXPECT_EQ(out.TotalFee(), 15'200'000'000);
}

TEST(FeeModelTest, TwentyBillionYuanSellBeatsUInt64IntermediateOverflow) {
  // 100 yuan * 40,000,000,000 shares = 4e16 fixed-point notional.
  // Multiplying by stamp_tax_ppm (500) yields 2e19 > UINT64_MAX
  // (~1.8446744e19), so it overflows both int64_t and uint64_t; 128-bit
  // intermediates are required for the fee computation.
  const FeeModel model;
  OrderFeeState state;
  FeeBreakdown out;
  ASSERT_TRUE(model.ComputeIncrementalFee(Side::kSell, 1'000'000, 40'000'000'000,
                                          &state, &out));
  EXPECT_EQ(out.notional, 40'000'000'000'000'000);
  EXPECT_EQ(out.commission, 10'000'000'000'000);
  EXPECT_EQ(out.stamp_tax, 20'000'000'000'000);
  EXPECT_EQ(out.transfer_fee, 400'000'000'000);
  EXPECT_EQ(out.TotalFee(), 30'400'000'000'000);
}

TEST(FeeModelTest, MinimumCommissionChargedOnceAcrossThreePartialFills) {
  const FeeModel model;
  OrderFeeState state;
  FeeBreakdown f1;
  FeeBreakdown f2;
  FeeBreakdown f3;

  // Each partial fill notional = 100,000 * 100 = 10,000,000 (1,000 yuan).
  // Raw commission per fill is 2,500 (0.25 yuan), well below the 50,000 min.
  ASSERT_TRUE(model.ComputeIncrementalFee(Side::kBuy, 100'000, 100, &state,
                                          &f1));
  ASSERT_TRUE(model.ComputeIncrementalFee(Side::kBuy, 100'000, 100, &state,
                                          &f2));
  ASSERT_TRUE(model.ComputeIncrementalFee(Side::kBuy, 100'000, 100, &state,
                                          &f3));

  EXPECT_EQ(f1.notional, 10'000'000);
  EXPECT_EQ(f2.notional, 10'000'000);
  EXPECT_EQ(f3.notional, 10'000'000);
  EXPECT_EQ(f1.commission, 50'000);
  EXPECT_EQ(f2.commission, 0);
  EXPECT_EQ(f3.commission, 0);
  EXPECT_EQ(state.cum_notional, 30'000'000);
  EXPECT_EQ(state.cum_commission_charged, 50'000);
  EXPECT_EQ(state.fill_count, 3U);
}

TEST(FeeModelTest, MinimumCommissionTransitionsToCumulativeRawDelta) {
  const FeeModel model;
  OrderFeeState state;
  FeeBreakdown f1;
  FeeBreakdown f2;
  FeeBreakdown f3;

  // Fill 1: cum notional 1e8 -> raw commission 25,000 (below minimum).
  // Fill 2: cum notional 2.5e8 -> raw commission 62,500 (above minimum).
  // Fill 3: cum notional 3.5e8 -> raw commission 87,500.
  ASSERT_TRUE(model.ComputeIncrementalFee(Side::kBuy, 100'000, 1000, &state,
                                          &f1));
  ASSERT_TRUE(model.ComputeIncrementalFee(Side::kBuy, 100'000, 1500, &state,
                                          &f2));
  ASSERT_TRUE(model.ComputeIncrementalFee(Side::kBuy, 100'000, 1000, &state,
                                          &f3));

  EXPECT_EQ(f1.commission, 50'000);
  EXPECT_EQ(f2.commission, 12'500);
  EXPECT_EQ(f3.commission, 25'000);
  EXPECT_EQ(f1.commission + f2.commission + f3.commission, 87'500);
  EXPECT_EQ(state.cum_commission_charged, 87'500);
  EXPECT_EQ(state.cum_notional, 350'000'000);
}

TEST(FeeModelTest, StampTaxOnlyOnSell) {
  const FeeModel model;
  const Price price = 100'000;
  const Qty qty = 1000;  // notional 1e8

  OrderFeeState buy_state;
  FeeBreakdown buy;
  ASSERT_TRUE(model.ComputeIncrementalFee(Side::kBuy, price, qty, &buy_state,
                                          &buy));
  EXPECT_EQ(buy.stamp_tax, 0);
  EXPECT_EQ(buy_state.cum_stamp_tax_charged, 0);

  OrderFeeState sell_state;
  FeeBreakdown sell;
  ASSERT_TRUE(model.ComputeIncrementalFee(Side::kSell, price, qty,
                                          &sell_state, &sell));
  EXPECT_EQ(sell.stamp_tax, 50'000);  // 5 bps of 10,000 yuan = 5 yuan
  EXPECT_EQ(sell_state.cum_stamp_tax_charged, 50'000);
}

TEST(FeeModelTest, SubFenFeesRoundUpToNextFen) {
  const FeeModel model;
  // notional = 10,001 * 25,000 = 250,025,000 (25,002.5 yuan).
  // commission raw = 62,506.25 -> ceil to fen = 62,600 (6.26 yuan).
  // transfer raw   = 2,500.25  -> ceil to fen = 2,600.
  // stamp raw      = 125,012.5 -> ceil to fen = 125,100.
  OrderFeeState buy_state;
  FeeBreakdown buy;
  ASSERT_TRUE(model.ComputeIncrementalFee(Side::kBuy, 10'001, 25'000,
                                          &buy_state, &buy));
  EXPECT_EQ(buy.notional, 250'025'000);
  EXPECT_EQ(buy.commission, 62'600);
  EXPECT_EQ(buy.transfer_fee, 2'600);
  EXPECT_EQ(buy.stamp_tax, 0);
  EXPECT_EQ(buy.commission % 100, 0);
  EXPECT_EQ(buy.transfer_fee % 100, 0);

  OrderFeeState sell_state;
  FeeBreakdown sell;
  ASSERT_TRUE(model.ComputeIncrementalFee(Side::kSell, 10'001, 25'000,
                                          &sell_state, &sell));
  EXPECT_EQ(sell.commission, 62'600);
  EXPECT_EQ(sell.transfer_fee, 2'600);
  EXPECT_EQ(sell.stamp_tax, 125'100);
  EXPECT_EQ(sell.stamp_tax % 100, 0);
}

TEST(FeeModelTest, ExactFenMultipleIsNotRoundedUpFurther) {
  const FeeModel model;
  // notional = 100,000 * 2,500 = 250,000,000 (25,000 yuan).
  OrderFeeState state;
  FeeBreakdown out;
  ASSERT_TRUE(model.ComputeIncrementalFee(Side::kSell, 100'000, 2'500, &state,
                                          &out));
  EXPECT_EQ(out.commission, 62'500);   // 6.25 yuan exact
  EXPECT_EQ(out.stamp_tax, 125'000);   // 12.50 yuan exact
  EXPECT_EQ(out.transfer_fee, 2'500);  // 0.25 yuan exact
}

TEST(FeeModelTest, RejectsInvalidInputsAndLeavesStateUntouched) {
  const FeeModel model;
  OrderFeeState state;
  FeeBreakdown out;

  EXPECT_FALSE(model.ComputeIncrementalFee(Side::kBuy, 0, 100, &state, &out));
  EXPECT_FALSE(model.ComputeIncrementalFee(Side::kBuy, -1, 100, &state, &out));
  EXPECT_FALSE(model.ComputeIncrementalFee(Side::kBuy, 100, 0, &state, &out));
  EXPECT_FALSE(model.ComputeIncrementalFee(Side::kBuy, 100, -1, &state, &out));
  EXPECT_FALSE(model.ComputeIncrementalFee(Side::kBuy, 100, 100, nullptr,
                                           &out));
  EXPECT_FALSE(model.ComputeIncrementalFee(Side::kBuy, 100, 100, &state,
                                           nullptr));

  OrderFeeState negative_state;
  negative_state.cum_notional = -1;
  EXPECT_FALSE(model.ComputeIncrementalFee(Side::kBuy, 100, 100,
                                           &negative_state, &out));

  OrderFeeState overcharged_state;
  overcharged_state.cum_commission_charged = 100'000;
  EXPECT_FALSE(model.ComputeIncrementalFee(Side::kBuy, 100, 100,
                                           &overcharged_state, &out));
  EXPECT_EQ(overcharged_state.cum_notional, 0);
  EXPECT_EQ(overcharged_state.fill_count, 0U);
}

TEST(FeeModelTest, RejectsInvalidConfig) {
  FeeBreakdown out;
  OrderFeeState state;
  {
    FeeConfig config;
    config.commission_ppm = -1;
    EXPECT_FALSE(FeeModel(config).ComputeIncrementalFee(
        Side::kBuy, 100, 100, &state, &out));
  }
  {
    FeeConfig config;
    config.min_commission = -1;
    EXPECT_FALSE(FeeModel(config).ComputeIncrementalFee(
        Side::kBuy, 100, 100, &state, &out));
  }
  {
    FeeConfig config;
    config.stamp_tax_ppm = -1;
    EXPECT_FALSE(FeeModel(config).ComputeIncrementalFee(
        Side::kBuy, 100, 100, &state, &out));
  }
  {
    FeeConfig config;
    config.transfer_fee_ppm = -1;
    EXPECT_FALSE(FeeModel(config).ComputeIncrementalFee(
        Side::kBuy, 100, 100, &state, &out));
  }
  {
    FeeConfig config;
    config.rounding_unit = 0;
    EXPECT_FALSE(FeeModel(config).ComputeIncrementalFee(
        Side::kBuy, 100, 100, &state, &out));
  }
}

TEST(FeeModelTest, ReturnsFalseOnOverflowInsteadOfWrapping) {
  constexpr Price kMaxPrice = std::numeric_limits<Price>::max();

  {
    // price * qty exceeds trading::Price range.
    const FeeModel model;
    OrderFeeState state;
    FeeBreakdown out;
    EXPECT_FALSE(model.ComputeIncrementalFee(Side::kBuy, kMaxPrice, 2, &state,
                                             &out));
    EXPECT_EQ(state.fill_count, 0U);
  }
  {
    // Cumulative notional exceeds trading::Price range.
    const FeeModel model;
    OrderFeeState state;
    state.cum_notional = kMaxPrice - 10;
    FeeBreakdown out;
    EXPECT_FALSE(model.ComputeIncrementalFee(Side::kBuy, 100, 1, &state,
                                             &out));
    EXPECT_EQ(state.cum_notional, kMaxPrice - 10);
  }
  {
    // Fee result cannot be narrowed to trading::Price.
    FeeConfig config;
    config.commission_ppm = std::numeric_limits<std::int64_t>::max();
    const FeeModel model(config);
    OrderFeeState state;
    FeeBreakdown out;
    EXPECT_FALSE(model.ComputeIncrementalFee(Side::kBuy, kMaxPrice, 1,
                                             &state, &out));
    EXPECT_EQ(state.fill_count, 0U);
    EXPECT_EQ(state.cum_notional, 0);
  }
}

TEST(FeeModelTest, EstimateOrderFeeHelpersMatchSingleFill) {
  const FeeModel model;
  const Price price = 100'000;
  const Qty qty = 1000;  // notional 1e8

  const auto buy_fee = model.EstimateOrderFee(Side::kBuy, price, qty);
  ASSERT_TRUE(buy_fee.has_value());
  EXPECT_EQ(*buy_fee, model.EstimateBuyFee(price, qty));
  EXPECT_EQ(*buy_fee, 51'000);  // 50,000 commission + 1,000 transfer

  const auto sell_fee = model.EstimateOrderFee(Side::kSell, price, qty);
  ASSERT_TRUE(sell_fee.has_value());
  EXPECT_EQ(*sell_fee, 101'000);  // + 50,000 stamp tax

  EXPECT_FALSE(model.EstimateBuyFee(0, qty).has_value());
  EXPECT_FALSE(model.EstimateBuyFee(price, 0).has_value());
}

TEST(FeeModelTest, EstimateOrderFeeReturnsNulloptOnOverflowAndZeroOnZeroFee) {
  constexpr Price kMaxPrice = std::numeric_limits<Price>::max();
  const FeeModel model;
  EXPECT_FALSE(model.EstimateBuyFee(kMaxPrice, 2).has_value());
  EXPECT_FALSE(model.EstimateOrderFee(Side::kSell, kMaxPrice, 2).has_value());
  EXPECT_FALSE(model.EstimateBuyFee(-1, 100).has_value());

  FeeConfig zero_config;
  zero_config.commission_ppm = 0;
  zero_config.min_commission = 0;
  zero_config.stamp_tax_ppm = 0;
  zero_config.transfer_fee_ppm = 0;
  const FeeModel zero_model(zero_config);
  const auto buy_fee = zero_model.EstimateOrderFee(Side::kBuy, 100'000, 1000);
  ASSERT_TRUE(buy_fee.has_value());
  EXPECT_EQ(*buy_fee, 0);
  const auto sell_fee = zero_model.EstimateOrderFee(Side::kSell, 100'000, 1000);
  ASSERT_TRUE(sell_fee.has_value());
  EXPECT_EQ(*sell_fee, 0);
  EXPECT_EQ(zero_model.EstimateBuyFee(100'000, 1000), std::optional<Price>{0});
}

TEST(PriceLimitConstraintTest, CheckOrderPriceLimitTable) {
  const PriceLimitBounds bounds{110'000, 90'000};  // 11.00 / 9.00

  // Buy above limit_up is rejected.
  EXPECT_EQ(CheckOrderPriceLimit(Side::kBuy, OrderType::kLimit, 110'100,
                                 bounds),
            PriceLimitAction::kRejectOutOfLimit);
  // Buy exactly at limit_up may rest and queue.
  EXPECT_EQ(CheckOrderPriceLimit(Side::kBuy, OrderType::kLimit, 110'000,
                                 bounds),
            PriceLimitAction::kAllowQueueOnly);
  // Buy below limit_up is allowed.
  EXPECT_EQ(CheckOrderPriceLimit(Side::kBuy, OrderType::kLimit, 109'900,
                                 bounds),
            PriceLimitAction::kAllow);
  // Buy below limit_down is rejected.
  EXPECT_EQ(CheckOrderPriceLimit(Side::kBuy, OrderType::kLimit, 89'900,
                                 bounds),
            PriceLimitAction::kRejectOutOfLimit);

  // Sell below limit_down is rejected.
  EXPECT_EQ(CheckOrderPriceLimit(Side::kSell, OrderType::kLimit, 89'900,
                                 bounds),
            PriceLimitAction::kRejectOutOfLimit);
  // Sell exactly at limit_down may rest and queue.
  EXPECT_EQ(CheckOrderPriceLimit(Side::kSell, OrderType::kLimit, 90'000,
                                 bounds),
            PriceLimitAction::kAllowQueueOnly);
  // Sell above limit_down is allowed.
  EXPECT_EQ(CheckOrderPriceLimit(Side::kSell, OrderType::kLimit, 90'100,
                                 bounds),
            PriceLimitAction::kAllow);
  // Sell above limit_up is rejected.
  EXPECT_EQ(CheckOrderPriceLimit(Side::kSell, OrderType::kLimit, 110'100,
                                 bounds),
            PriceLimitAction::kRejectOutOfLimit);
}

TEST(PriceLimitConstraintTest, ZeroBoundsAndMarketOrdersAlwaysAllow) {
  const PriceLimitBounds no_bounds{0, 0};
  EXPECT_EQ(CheckOrderPriceLimit(Side::kBuy, OrderType::kLimit, 1'000'000,
                                 no_bounds),
            PriceLimitAction::kAllow);
  EXPECT_EQ(CheckOrderPriceLimit(Side::kSell, OrderType::kLimit, 1,
                                 no_bounds),
            PriceLimitAction::kAllow);

  const PriceLimitBounds bounds{110'000, 90'000};
  EXPECT_EQ(CheckOrderPriceLimit(Side::kBuy, OrderType::kMarket, 1'000'000,
                                 bounds),
            PriceLimitAction::kAllow);
  EXPECT_EQ(CheckOrderPriceLimit(Side::kSell, OrderType::kMarket, 1, bounds),
            PriceLimitAction::kAllow);
}

TEST(PriceLimitConstraintTest, SealedAndUnsealedBars) {
  const PriceLimitBounds bounds{110'000, 90'000};

  // Full-bar limit-up seal: every trade at limit_up.
  EXPECT_TRUE(IsLimitUpSealed(110'000, 110'000, bounds));
  // Opened intraday: low < limit_up.
  EXPECT_FALSE(IsLimitUpSealed(110'000, 109'900, bounds));
  EXPECT_FALSE(IsLimitUpSealed(110'000, 110'000, PriceLimitBounds{0, 90'000}));

  // Full-bar limit-down seal: every trade at limit_down.
  EXPECT_TRUE(IsLimitDownSealed(90'000, 90'000, bounds));
  // Opened intraday: high > limit_down.
  EXPECT_FALSE(IsLimitDownSealed(90'100, 90'000, bounds));
  EXPECT_FALSE(IsLimitDownSealed(90'000, 90'000, PriceLimitBounds{110'000, 0}));

  // Limit-up sealed bar blocks buys, allows sells.
  EXPECT_FALSE(CanOrderFillOnBar(Side::kBuy, 110'000, 110'000, bounds));
  EXPECT_TRUE(CanOrderFillOnBar(Side::kSell, 110'000, 110'000, bounds));
  // Unsealed limit-up bar (low < limit_up) allows buys.
  EXPECT_TRUE(CanOrderFillOnBar(Side::kBuy, 110'000, 109'900, bounds));

  // Limit-down sealed bar blocks sells, allows buys.
  EXPECT_FALSE(CanOrderFillOnBar(Side::kSell, 90'000, 90'000, bounds));
  EXPECT_TRUE(CanOrderFillOnBar(Side::kBuy, 90'000, 90'000, bounds));
  // Unsealed limit-down bar (high > limit_down) allows sells.
  EXPECT_TRUE(CanOrderFillOnBar(Side::kSell, 90'100, 90'000, bounds));

  // No bounds: anything can fill.
  const PriceLimitBounds no_bounds{0, 0};
  EXPECT_TRUE(CanOrderFillOnBar(Side::kBuy, 1, 1, no_bounds));
  EXPECT_TRUE(CanOrderFillOnBar(Side::kSell, 1, 1, no_bounds));
}

TEST(PriceLimitConstraintTest, ExecPriceBoundsAndCrossingGate) {
  const PriceLimitBounds bounds{110'000, 90'000};

  EXPECT_TRUE(IsExecPriceWithinLimits(110'000, bounds));
  EXPECT_TRUE(IsExecPriceWithinLimits(90'000, bounds));
  EXPECT_TRUE(IsExecPriceWithinLimits(100'000, bounds));
  EXPECT_FALSE(IsExecPriceWithinLimits(110'100, bounds));
  EXPECT_FALSE(IsExecPriceWithinLimits(89'900, bounds));
  EXPECT_TRUE(IsExecPriceWithinLimits(110'100, PriceLimitBounds{0, 0}));

  // Buy fills at or below order_price, within bounds.
  EXPECT_TRUE(CanFillAtLimit(Side::kBuy, 100'000, 99'000, bounds));
  EXPECT_TRUE(CanFillAtLimit(Side::kBuy, 100'000, 100'000, bounds));
  EXPECT_FALSE(CanFillAtLimit(Side::kBuy, 100'000, 100'100, bounds));
  EXPECT_FALSE(CanFillAtLimit(Side::kBuy, 110'000, 110'100, bounds));

  // Sell fills at or above order_price, within bounds.
  EXPECT_TRUE(CanFillAtLimit(Side::kSell, 100'000, 101'000, bounds));
  EXPECT_TRUE(CanFillAtLimit(Side::kSell, 100'000, 100'000, bounds));
  EXPECT_FALSE(CanFillAtLimit(Side::kSell, 100'000, 99'900, bounds));
  EXPECT_FALSE(CanFillAtLimit(Side::kSell, 90'000, 89'900, bounds));

  // Non-positive order_price behaves as market: bounds still enforced.
  EXPECT_TRUE(CanFillAtLimit(Side::kBuy, 0, 105'000, bounds));
  EXPECT_FALSE(CanFillAtLimit(Side::kBuy, 0, 115'000, bounds));
}

}  // namespace
