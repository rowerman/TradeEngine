#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>

#include "backtest/slippage_model.h"
#include "trading_common/fixed_point.h"
#include "trading_common/types.h"

namespace {

using backtest::AlignSlippagePriceToTick;
using backtest::CeilPriceToTick;
using backtest::FloorPriceToTick;
using backtest::SlippageConfig;
using backtest::SlippageContext;
using backtest::SlippageMode;
using backtest::SlippageModel;
using trading::Price;
using trading::Side;

constexpr Price kTenYuan = trading::ToFixedPrice(10.0);
constexpr Price kTick = trading::kPriceTick;

TEST(SlippageTickAlignTest, ExactMultiplesUnchanged) {
  EXPECT_EQ(CeilPriceToTick(kTenYuan, kTick), kTenYuan);
  EXPECT_EQ(FloorPriceToTick(kTenYuan, kTick), kTenYuan);
}

TEST(SlippageTickAlignTest, PlusOneUnitRoundsConservatively) {
  EXPECT_EQ(CeilPriceToTick(kTenYuan + 1, kTick), kTenYuan + kTick);
  EXPECT_EQ(FloorPriceToTick(kTenYuan + 1, kTick), kTenYuan);
}

TEST(SlippageTickAlignTest, TickMinusOneUnitRoundsConservatively) {
  EXPECT_EQ(CeilPriceToTick(kTenYuan + kTick - 1, kTick), kTenYuan + kTick);
  EXPECT_EQ(FloorPriceToTick(kTenYuan + kTick - 1, kTick), kTenYuan);
}

TEST(SlippageTickAlignTest, OverflowSaturatesAndNonPositiveTickIsNoOp) {
  constexpr Price kMax = std::numeric_limits<Price>::max();
  EXPECT_EQ(CeilPriceToTick(kMax, kTick), kMax);
  EXPECT_EQ(CeilPriceToTick(kTenYuan + 1, 0), kTenYuan + 1);
  EXPECT_EQ(FloorPriceToTick(kTenYuan + 1, -kTick), kTenYuan + 1);
}

TEST(SlippageTickAlignTest, NegativePricesAlignCleanly) {
  EXPECT_EQ(CeilPriceToTick(-150, 100), -100);
  EXPECT_EQ(FloorPriceToTick(-150, 100), -200);
  EXPECT_EQ(FloorPriceToTick(-100, 100), -100);
  EXPECT_EQ(CeilPriceToTick(std::numeric_limits<Price>::min(), 100),
            std::numeric_limits<Price>::min() + 8);
  EXPECT_EQ(FloorPriceToTick(std::numeric_limits<Price>::min(), 100),
            std::numeric_limits<Price>::min());
}

TEST(SlippageTickAlignTest, AlignDispatchesBySide) {
  EXPECT_EQ(AlignSlippagePriceToTick(Side::kBuy, kTenYuan + 1, kTick),
            kTenYuan + kTick);
  EXPECT_EQ(AlignSlippagePriceToTick(Side::kSell, kTenYuan + 1, kTick),
            kTenYuan);
}

TEST(SlippageModelTest, ZeroModeLeavesPricesUntouched) {
  const SlippageModel model{SlippageConfig{SlippageMode::kZero}};
  const SlippageContext ctx{100'000, 1'000'000, 0.02};
  const Price off_tick = kTenYuan + 37;
  EXPECT_EQ(model.ComputeSlippageFraction(ctx), 0.0);
  ASSERT_TRUE(model.ApplySlippage(Side::kBuy, off_tick, ctx).has_value());
  EXPECT_EQ(*model.ApplySlippage(Side::kBuy, off_tick, ctx), off_tick);
  ASSERT_TRUE(model.ApplySlippage(Side::kSell, off_tick, ctx).has_value());
  EXPECT_EQ(*model.ApplySlippage(Side::kSell, off_tick, ctx), off_tick);
}

TEST(SlippageModelTest, FixedBpsSmallSlippageIsNotRoundedToZero) {
  SlippageConfig cfg;
  cfg.mode = SlippageMode::kFixedBps;
  cfg.fixed_bps = 0.1;  // 1e-5 fraction on 10.00 yuan = 0.0001 yuan
  const SlippageModel model{cfg};
  const SlippageContext ctx{};

  EXPECT_NEAR(model.ComputeSlippageFraction(ctx), 1e-5, 1e-15);

  const auto buy = model.ApplySlippage(Side::kBuy, kTenYuan, ctx);
  ASSERT_TRUE(buy.has_value());
  EXPECT_EQ(*buy, kTenYuan + kTick);

  const auto sell = model.ApplySlippage(Side::kSell, kTenYuan, ctx);
  ASSERT_TRUE(sell.has_value());
  EXPECT_EQ(*sell, kTenYuan - kTick);
}

TEST(SlippageModelTest, FixedBpsCapsAtMaxSlippage) {
  SlippageConfig cfg;
  cfg.mode = SlippageMode::kFixedBps;
  cfg.fixed_bps = 500.0;
  cfg.max_slippage_bps = 50.0;
  const SlippageModel model{cfg};
  EXPECT_NEAR(model.ComputeSlippageFraction({}), 0.005, 1e-15);
}

TEST(SlippageModelTest, SqrtImpactMatchesFormulaAndWorsensMonotonically) {
  SlippageConfig cfg;
  cfg.mode = SlippageMode::kSqrtImpact;
  cfg.impact_coeff_k = 0.5;
  cfg.max_slippage_bps = 100.0;
  const SlippageModel model{cfg};

  const double sigma = 0.02;
  const trading::Qty adv = 1'000'000;
  const trading::Qty qtys[] = {1'000, 10'000, 100'000, 250'000};

  Price prev_buy = 0;
  Price prev_sell = std::numeric_limits<Price>::max();
  for (const trading::Qty qty : qtys) {
    const SlippageContext ctx{qty, adv, sigma};
    const double expected =
        0.5 * sigma * std::sqrt(static_cast<double>(qty) / adv);
    const double fraction = model.ComputeSlippageFraction(ctx);
    EXPECT_NEAR(fraction, expected, 1e-12);
    EXPECT_LE(fraction, 0.01);

    const auto buy = model.ApplySlippage(Side::kBuy, kTenYuan, ctx);
    const auto sell = model.ApplySlippage(Side::kSell, kTenYuan, ctx);
    ASSERT_TRUE(buy.has_value());
    ASSERT_TRUE(sell.has_value());
    EXPECT_GT(*buy, kTenYuan);
    EXPECT_LT(*sell, kTenYuan);
    EXPECT_GE(*buy, prev_buy);
    EXPECT_LE(*sell, prev_sell);
    prev_buy = *buy;
    prev_sell = *sell;
  }
}

TEST(SlippageModelTest, ZeroOrNegativeAdvFallsBackToConservativeCap) {
  SlippageConfig cfg;
  cfg.mode = SlippageMode::kSqrtImpact;
  cfg.max_slippage_bps = 250.0;  // 0.025 fraction
  const SlippageModel model{cfg};
  const double sigma = 0.02;

  for (const trading::Qty adv : {trading::Qty{0}, trading::Qty{-1}}) {
    const SlippageContext ctx{10'000, adv, sigma};
    const double fraction = model.ComputeSlippageFraction(ctx);
    ASSERT_TRUE(std::isfinite(fraction));
    EXPECT_DOUBLE_EQ(fraction, 0.025);

    const auto buy = model.ApplySlippage(Side::kBuy, kTenYuan, ctx);
    const auto sell = model.ApplySlippage(Side::kSell, kTenYuan, ctx);
    ASSERT_TRUE(buy.has_value());
    ASSERT_TRUE(sell.has_value());
    EXPECT_TRUE(std::isfinite(static_cast<double>(*buy)));
    EXPECT_TRUE(std::isfinite(static_cast<double>(*sell)));
    EXPECT_EQ(*buy, kTenYuan + trading::ToFixedPrice(0.25));
    EXPECT_EQ(*sell, kTenYuan - trading::ToFixedPrice(0.25));
  }
}

TEST(SlippageModelTest, NonFiniteAndNegativeInputsStayFinite) {
  SlippageConfig cfg;
  cfg.mode = SlippageMode::kSqrtImpact;
  SlippageConfig bad_cfg = cfg;
  bad_cfg.impact_coeff_k = std::numeric_limits<double>::quiet_NaN();
  const SlippageModel nan_model{bad_cfg};
  EXPECT_DOUBLE_EQ(nan_model.ComputeSlippageFraction({10'000, 1'000'000, 0.02}),
                   0.0);

  SlippageConfig inf_cfg = cfg;
  inf_cfg.impact_coeff_k = std::numeric_limits<double>::infinity();
  const SlippageModel inf_k_model{inf_cfg};
  const SlippageContext inf_ctx{10'000, 1'000'000,
                                std::numeric_limits<double>::infinity()};
  const double inf_fraction = inf_k_model.ComputeSlippageFraction(inf_ctx);
  ASSERT_TRUE(std::isfinite(inf_fraction));
  EXPECT_GE(inf_fraction, 0.0);

  const SlippageModel base_model{cfg};
  const double nan_sigma =
      base_model.ComputeSlippageFraction({10'000, 1'000'000,
                                          std::numeric_limits<double>::quiet_NaN()});
  ASSERT_TRUE(std::isfinite(nan_sigma));
  EXPECT_GE(nan_sigma, 0.0);
  const double neg_sigma =
      base_model.ComputeSlippageFraction({10'000, 1'000'000, -0.02});
  ASSERT_TRUE(std::isfinite(neg_sigma));
  EXPECT_GE(neg_sigma, 0.0);

  SlippageConfig neg_k_cfg = cfg;
  neg_k_cfg.impact_coeff_k = -0.5;
  const SlippageModel neg_k_model{neg_k_cfg};
  const double neg_k =
      neg_k_model.ComputeSlippageFraction({10'000, 1'000'000, 0.02});
  ASSERT_TRUE(std::isfinite(neg_k));
  EXPECT_GE(neg_k, 0.0);

  const auto buy = inf_k_model.ApplySlippage(Side::kBuy, kTenYuan, inf_ctx);
  const auto sell = inf_k_model.ApplySlippage(Side::kSell, kTenYuan, inf_ctx);
  ASSERT_TRUE(buy.has_value());
  ASSERT_TRUE(sell.has_value());
  EXPECT_GT(*buy, 0);
  EXPECT_GT(*sell, 0);
  EXPECT_TRUE(std::isfinite(static_cast<double>(*buy)));
  EXPECT_TRUE(std::isfinite(static_cast<double>(*sell)));
}

TEST(SlippageModelTest, ExtremeSlippageSellStaysPositive) {
  SlippageConfig cfg;
  cfg.mode = SlippageMode::kFixedBps;
  cfg.fixed_bps = 20'000.0;     // 200%
  cfg.max_slippage_bps = 20'000.0;
  const SlippageModel model{cfg};
  const SlippageContext ctx{};

  const auto sell = model.ApplySlippage(Side::kSell, kTenYuan, ctx);
  ASSERT_TRUE(sell.has_value());
  EXPECT_GT(*sell, 0);
  EXPECT_EQ(*sell, kTick);

  const auto tiny_sell = model.ApplySlippage(Side::kSell, 50, ctx);
  ASSERT_TRUE(tiny_sell.has_value());
  EXPECT_GT(*tiny_sell, 0);
}

TEST(SlippageModelTest, InvalidBasePriceOrTickReturnsNullopt) {
  SlippageConfig cfg;
  cfg.mode = SlippageMode::kFixedBps;
  cfg.fixed_bps = 5.0;
  const SlippageModel model{cfg};
  const SlippageContext ctx{};

  EXPECT_FALSE(model.ApplySlippage(Side::kBuy, 0, ctx).has_value());
  EXPECT_FALSE(model.ApplySlippage(Side::kBuy, -100, ctx).has_value());
  EXPECT_FALSE(model.ApplySlippage(Side::kSell, -1, ctx).has_value());

  SlippageConfig bad_tick = cfg;
  bad_tick.tick_size = 0;
  const SlippageModel zero_tick{bad_tick};
  EXPECT_FALSE(zero_tick.ApplySlippage(Side::kBuy, kTenYuan, ctx).has_value());
  bad_tick.tick_size = -kTick;
  const SlippageModel neg_tick{bad_tick};
  EXPECT_FALSE(neg_tick.ApplySlippage(Side::kSell, kTenYuan, ctx).has_value());
}

}  // namespace
