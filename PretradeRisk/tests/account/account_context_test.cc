#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
#include <vector>

#include "riskgate/account/account_context.h"
#include "riskgate/rules/balance_rule.h"
#include "riskgate/rules/concepts.h"
#include "trading_common/events.h"
#include "../support/rule_test_helpers.h"

namespace {

static_assert(
    riskgate::RiskRule<riskgate::BalanceRule, riskgate::AccountContext>);

trading::OrderCommand MakeCommand(trading::Side side,
                                  trading::Price price,
                                  trading::Qty qty,
                                  trading::OrderId order_id,
                                  trading::AccountId account_id = 9) {
  trading::OrderCommand command;
  command.req_id = order_id + 1000;
  command.cmd_type = trading::CmdType::kNewOrder;
  command.order_type = trading::OrderType::kLimit;
  command.side = side;
  command.symbol_id = 7;
  command.order_id = order_id;
  command.account_id = account_id;
  command.price = price;
  command.qty = qty;
  return command;
}

trading::RiskOrderRequest MakeRequest(
    trading::Side side,
    trading::Price price,
    trading::Qty qty,
    trading::OrderId order_id,
    trading::AccountId account_id = 9,
    const trading::OrderFeeTerms& fee_terms = {}) {
  return {
      .command = MakeCommand(side, price, qty, order_id, account_id),
      .fee_terms = fee_terms,
  };
}

trading::TradeEvent MakeBuyTrade(trading::Price exec_price,
                                 trading::Qty exec_qty,
                                 trading::Qty buyer_leaves) {
  return {
      .trade_id = 100,
      .symbol_id = 7,
      .aggressor_side = trading::Side::kBuy,
      .exec_price = exec_price,
      .exec_qty = exec_qty,
      .maker_order_id = 2,
      .maker_account_id = 10,
      .maker_leaves_qty = 100,
      .taker_order_id = 1,
      .taker_account_id = 9,
      .taker_leaves_qty = buyer_leaves,
      .timestamp_ns = 1,
  };
}

trading::TradeEvent MakeSellTrade(trading::Price exec_price,
                                  trading::Qty exec_qty,
                                  trading::Qty seller_leaves) {
  return {
      .trade_id = 101,
      .symbol_id = 7,
      .aggressor_side = trading::Side::kSell,
      .exec_price = exec_price,
      .exec_qty = exec_qty,
      .maker_order_id = 3,
      .maker_account_id = 10,
      .maker_leaves_qty = 100,
      .taker_order_id = 2,
      .taker_account_id = 9,
      .taker_leaves_qty = seller_leaves,
      .timestamp_ns = 2,
  };
}

TEST(AccountContextTest, SettlesBuyPriceImprovementAndCancel) {
  riskgate::AccountContext context(9, 10'500'000);
  riskgate::BalanceRule rule;
  const riskgate::RiskConfig config;
  ASSERT_TRUE(
      riskgate::test_support::EvaluateRule(
          rule,
          MakeRequest(trading::Side::kBuy, 105'000, 100, 1),
          context, config)
          .approved);

  const trading::TradeEvent trade = MakeBuyTrade(102'000, 60, 40);
  EXPECT_EQ(context.ApplyTrade(trade, trading::Side::kBuy),
            riskgate::AccountEventStatus::kOk);

  EXPECT_EQ(context.balance.AvailableCash(), 180'000);
  EXPECT_EQ(context.balance.FrozenCash(), 4'200'000);
  EXPECT_EQ(context.balance.AvailablePosition(7), 60);
  ASSERT_NE(context.balance.FindFreezeRecord(1), nullptr);
  EXPECT_EQ(context.balance.FindFreezeRecord(1)->leaves_qty, 40);

  const trading::OrderCanceledEvent canceled{
      .req_id = 2000,
      .order_id = 1,
      .account_id = 9,
      .symbol_id = 7,
      .side = trading::Side::kBuy,
      .canceled_qty = 40,
      .timestamp_ns = 3,
  };
  EXPECT_EQ(context.ApplyCanceled(canceled),
            riskgate::AccountEventStatus::kOk);

  EXPECT_EQ(context.balance.AvailableCash(), 4'380'000);
  EXPECT_EQ(context.balance.FrozenCash(), 0);
  EXPECT_EQ(context.balance.AvailablePosition(7), 60);
  EXPECT_EQ(context.balance.ActiveOrderCount(), 0U);
}

TEST(AccountContextTest, AccountsForExecutedFeeOnBuySettlement) {
  riskgate::AccountContext context(9, 1'000'010);
  std::int64_t frozen_amount = 0;
  const trading::OrderFeeTerms fee_terms{
      .maker_fee_rate_ppm = 1,
      .taker_fee_rate_ppm = 10,
  };
  ASSERT_EQ(context.balance.FreezeBuy(1, 7, 10'000, 100, fee_terms,
                                      &frozen_amount),
            riskgate::BalanceFreezeStatus::kOk);
  ASSERT_EQ(frozen_amount, 1'000'010);

  const trading::TradeEvent trade = MakeBuyTrade(9'000, 100, 0);
  ASSERT_EQ(context.ApplyTrade(trade, trading::Side::kBuy),
            riskgate::AccountEventStatus::kOk);

  EXPECT_EQ(context.balance.AvailableCash(), 100'001);
  EXPECT_EQ(context.balance.FrozenCash(), 0);
  EXPECT_EQ(context.balance.AvailablePosition(7), 100);
  EXPECT_EQ(context.balance.ActiveOrderCount(), 0U);
}

TEST(AccountContextTest, SettlesSellTradeAndRestoresCanceledPosition) {
  riskgate::AccountContext context(9);
  ASSERT_TRUE(context.balance.SetAvailablePosition(7, 100));
  riskgate::BalanceRule rule;
  const riskgate::RiskConfig config;
  ASSERT_TRUE(
      riskgate::test_support::EvaluateRule(
          rule,
          MakeRequest(trading::Side::kSell, 100'000, 60, 2),
          context, config)
          .approved);

  const trading::TradeEvent trade = MakeSellTrade(100'000, 20, 40);
  EXPECT_EQ(context.ApplyTrade(trade, trading::Side::kSell),
            riskgate::AccountEventStatus::kOk);
  EXPECT_EQ(context.balance.AvailableCash(), 2'000'000);
  EXPECT_EQ(context.balance.AvailablePosition(7), 40);
  EXPECT_EQ(context.balance.FrozenPosition(7), 40);

  const trading::OrderCanceledEvent canceled{
      .req_id = 2000,
      .order_id = 2,
      .account_id = 9,
      .symbol_id = 7,
      .side = trading::Side::kSell,
      .canceled_qty = 40,
      .timestamp_ns = 3,
  };
  EXPECT_EQ(context.ApplyCanceled(canceled),
            riskgate::AccountEventStatus::kOk);
  EXPECT_EQ(context.balance.AvailablePosition(7), 80);
  EXPECT_EQ(context.balance.FrozenPosition(7), 0);
  EXPECT_EQ(context.balance.ActiveOrderCount(), 0U);
}

TEST(AccountContextTest, SettlesMakerRolesUsingMakerLeaves) {
  riskgate::AccountContext buyer(9, 10'500'105);
  riskgate::BalanceRule rule;
  const riskgate::RiskConfig config;
  const trading::OrderFeeTerms fee_terms{
      .maker_fee_rate_ppm = 1,
      .taker_fee_rate_ppm = 10,
  };
  ASSERT_TRUE(
      riskgate::test_support::EvaluateRule(
          rule,
          MakeRequest(
              trading::Side::kBuy, 105'000, 100, 1, 9, fee_terms),
          buyer, config)
          .approved);
  const trading::TradeEvent buy_maker_trade{
      .trade_id = 102,
      .symbol_id = 7,
      .aggressor_side = trading::Side::kSell,
      .exec_price = 102'000,
      .exec_qty = 20,
      .maker_order_id = 1,
      .maker_account_id = 9,
      .maker_leaves_qty = 80,
      .taker_order_id = 3,
      .taker_account_id = 10,
      .taker_leaves_qty = 100,
      .timestamp_ns = 4,
  };
  EXPECT_EQ(buyer.ApplyTrade(buy_maker_trade, trading::Side::kBuy),
            riskgate::AccountEventStatus::kOk);
  EXPECT_EQ(buyer.balance.AvailableCash(), 60'018);
  EXPECT_EQ(buyer.balance.FrozenCash(), 8'400'084);
  EXPECT_EQ(buyer.balance.AvailablePosition(7), 20);

  riskgate::AccountContext seller(9);
  ASSERT_TRUE(seller.balance.SetAvailablePosition(7, 100));
  ASSERT_TRUE(
      riskgate::test_support::EvaluateRule(
          rule,
          MakeRequest(
              trading::Side::kSell, 100'000, 60, 4, 9, fee_terms),
          seller, config)
          .approved);
  const trading::TradeEvent sell_maker_trade{
      .trade_id = 103,
      .symbol_id = 7,
      .aggressor_side = trading::Side::kBuy,
      .exec_price = 100'000,
      .exec_qty = 20,
      .maker_order_id = 4,
      .maker_account_id = 9,
      .maker_leaves_qty = 40,
      .taker_order_id = 5,
      .taker_account_id = 10,
      .taker_leaves_qty = 100,
      .timestamp_ns = 5,
  };
  EXPECT_EQ(seller.ApplyTrade(sell_maker_trade, trading::Side::kSell),
            riskgate::AccountEventStatus::kOk);
  EXPECT_EQ(seller.balance.AvailableCash(), 1'999'998);
  EXPECT_EQ(seller.balance.AvailablePosition(7), 40);
  EXPECT_EQ(seller.balance.FrozenPosition(7), 40);
}

TEST(AccountContextTest, DeductsExecutedFeeFromSellProceeds) {
  riskgate::AccountContext context(9);
  ASSERT_TRUE(context.balance.SetAvailablePosition(7, 1));
  const trading::OrderFeeTerms fee_terms{
      .maker_fee_rate_ppm = 1,
      .taker_fee_rate_ppm = 1'000,
  };
  ASSERT_EQ(context.balance.FreezeSell(2, 7, 1, fee_terms),
            riskgate::BalanceFreezeStatus::kOk);

  const trading::TradeEvent trade = MakeSellTrade(10'000, 1, 0);
  EXPECT_EQ(context.ApplyTrade(trade, trading::Side::kSell),
            riskgate::AccountEventStatus::kOk);
  EXPECT_EQ(context.balance.AvailableCash(), 9'990);
  EXPECT_EQ(context.balance.FrozenPosition(7), 0);
  EXPECT_EQ(context.balance.ActiveOrderCount(), 0U);
}

TEST(AccountContextTest, RejectsMismatchedOrDuplicateTradeWithoutMutation) {
  riskgate::AccountContext context(9, 10'500'000);
  riskgate::BalanceRule rule;
  const riskgate::RiskConfig config;
  ASSERT_TRUE(
      riskgate::test_support::EvaluateRule(
          rule,
          MakeRequest(trading::Side::kBuy, 105'000, 100, 1),
          context, config)
          .approved);

  trading::TradeEvent wrong_account = MakeBuyTrade(102'000, 60, 40);
  wrong_account.taker_account_id = 11;
  EXPECT_EQ(context.ApplyTrade(wrong_account, trading::Side::kBuy),
            riskgate::AccountEventStatus::kInvalidEvent);
  EXPECT_EQ(context.balance.AvailableCash(), 0);
  EXPECT_EQ(context.balance.FrozenCash(), 10'500'000);
  EXPECT_EQ(context.balance.AvailablePosition(7), 0);

  const trading::TradeEvent trade = MakeBuyTrade(102'000, 60, 40);
  ASSERT_EQ(context.ApplyTrade(trade, trading::Side::kBuy),
            riskgate::AccountEventStatus::kOk);
  EXPECT_EQ(context.ApplyTrade(trade, trading::Side::kBuy),
            riskgate::AccountEventStatus::kInvalidEvent);
  EXPECT_EQ(context.balance.AvailableCash(), 180'000);
  EXPECT_EQ(context.balance.FrozenCash(), 4'200'000);
  EXPECT_EQ(context.balance.AvailablePosition(7), 60);
  EXPECT_EQ(context.balance.FindFreezeRecord(1)->leaves_qty, 40);
}

TEST(AccountContextTest, RejectsSellSettlementCashOverflowAtomically) {
  const std::int64_t start_cash =
      std::numeric_limits<std::int64_t>::max() - 100;
  riskgate::AccountContext context(9, start_cash);
  ASSERT_TRUE(context.balance.SetAvailablePosition(7, 10));
  ASSERT_EQ(context.balance.FreezeSell(2, 7, 10),
            riskgate::BalanceFreezeStatus::kOk);

  const trading::TradeEvent trade = MakeSellTrade(100, 10, 0);
  EXPECT_EQ(context.ApplyTrade(trade, trading::Side::kSell),
            riskgate::AccountEventStatus::kOverflow);
  EXPECT_EQ(context.balance.AvailableCash(), start_cash);
  EXPECT_EQ(context.balance.AvailablePosition(7), 0);
  EXPECT_EQ(context.balance.FrozenPosition(7), 10);
  EXPECT_EQ(context.balance.FindFreezeRecord(2)->leaves_qty, 10);
}

TEST(AccountContextTest, RejectsInvalidCancelWithoutMutation) {
  riskgate::AccountContext context(9, 10'500'000);
  riskgate::BalanceRule rule;
  const riskgate::RiskConfig config;
  ASSERT_TRUE(
      riskgate::test_support::EvaluateRule(
          rule,
          MakeRequest(trading::Side::kBuy, 105'000, 100, 1),
          context, config)
          .approved);

  const trading::OrderCanceledEvent canceled{
      .req_id = 2000,
      .order_id = 1,
      .account_id = 9,
      .symbol_id = 7,
      .side = trading::Side::kBuy,
      .canceled_qty = 101,
      .timestamp_ns = 3,
  };
  EXPECT_EQ(context.ApplyCanceled(canceled),
            riskgate::AccountEventStatus::kInvalidEvent);
  EXPECT_EQ(context.balance.AvailableCash(), 0);
  EXPECT_EQ(context.balance.FrozenCash(), 10'500'000);
  EXPECT_EQ(context.balance.FindFreezeRecord(1)->leaves_qty, 100);
}

TEST(AccountContextTest, RejectsMalformedInitialState) {
  std::vector<riskgate::AccountInitialState> cases;
  cases.push_back(riskgate::AccountInitialState{
      .account_id = 9,
      .available_cash = 0,
      .frozen_cash = 0,
      .positions =
          {
              riskgate::PositionInitialState{
                  .symbol_id = 7,
                  .available_qty = 1,
                  .frozen_qty = 0,
              },
              riskgate::PositionInitialState{
                  .symbol_id = 7,
                  .available_qty = 2,
                  .frozen_qty = 0,
              },
          },
      .active_orders = {},
  });
  cases.push_back(riskgate::AccountInitialState{
      .account_id = 9,
      .available_cash = 0,
      .frozen_cash = 0,
      .positions = {},
      .active_orders =
          {
              riskgate::OrderFreezeRecord{
                  .order_id = 1,
                  .symbol_id = 7,
                  .side = trading::Side::kBuy,
                  .orig_freeze_price = 10'000,
                  .orig_qty = 10,
                  .leaves_qty = 10,
                  .fee_terms = {},
                  .estimated_fee = 0,
              },
              riskgate::OrderFreezeRecord{
                  .order_id = 1,
                  .symbol_id = 8,
                  .side = trading::Side::kBuy,
                  .orig_freeze_price = 10'000,
                  .orig_qty = 10,
                  .leaves_qty = 10,
                  .fee_terms = {},
                  .estimated_fee = 0,
              },
          },
  });
  cases.push_back(riskgate::AccountInitialState{
      .account_id = 9,
      .available_cash = 0,
      .frozen_cash = 0,
      .positions = {},
      .active_orders =
          {
              riskgate::OrderFreezeRecord{
                  .order_id = 1,
                  .symbol_id = 7,
                  .side = trading::Side::kBuy,
                  .orig_freeze_price = 10'000,
                  .orig_qty = 10,
                  .leaves_qty = 10,
                  .fee_terms =
                      trading::OrderFeeTerms{
                          .maker_fee_rate_ppm = 1'000'001,
                          .taker_fee_rate_ppm = 0,
                      },
                  .estimated_fee = 0,
              },
          },
  });
  cases.push_back(riskgate::AccountInitialState{
      .account_id = 9,
      .available_cash = 0,
      .frozen_cash = 0,
      .positions =
          {
              riskgate::PositionInitialState{
                  .symbol_id = 7,
                  .available_qty = 10,
                  .frozen_qty = 10,
              },
          },
      .active_orders = {},
  });
  cases.push_back(riskgate::AccountInitialState{
      .account_id = 9,
      .available_cash = 0,
      .frozen_cash = 0,
      .positions =
          {
              riskgate::PositionInitialState{
                  .symbol_id = 7,
                  .available_qty = 10,
                  .frozen_qty = 10,
              },
          },
      .active_orders =
          {
              riskgate::OrderFreezeRecord{
                  .order_id = 1,
                  .symbol_id = 7,
                  .side = trading::Side::kSell,
                  .orig_freeze_price = 0,
                  .orig_qty = 10,
                  .leaves_qty = 9,
                  .fee_terms = {},
                  .estimated_fee = 0,
              },
          },
  });

  for (const riskgate::AccountInitialState& state : cases) {
    EXPECT_FALSE(
        riskgate::AccountContext::FromInitialState(state).has_value());
  }
}

}  // namespace
