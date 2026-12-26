#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <utility>
#include <variant>
#include <vector>

#include "backtest/events.h"
#include "backtest/fee_and_constraint.h"
#include "backtest/portfolio.h"
#include "l2_queue_matcher.h"
#include "matchcore/book/order_book.h"
#include "trading_common/fixed_point.h"
#include "trading_common/types.h"

namespace {

__extension__ using Int128 = __int128;

using backtest::BookLevel;
using backtest::BookSnapshotEvent;
using backtest::FeeBreakdown;
using backtest::FeeConfig;
using backtest::L2Fill;
using backtest::L2QueueMatcher;
using backtest::kMaxBookDepth;
using backtest::PortfolioConfig;
using backtest::RejectReason;
using backtest::SettlementMode;
using backtest::SimPortfolio;
using backtest::TimestampNs;
using trading::OrderId;
using trading::OrderType;
using trading::Price;
using trading::Qty;
using trading::Side;
using trading::SymbolId;
using trading::ToFixedPrice;

constexpr SymbolId kSymbol = 1;
constexpr trading::AccountId kAccount = 1001;
using MatchBook = matchcore::OrderBook<256>;

Price Px(double yuan) { return ToFixedPrice(yuan); }
TimestampNs Ts(OrderId id) { return id * 1'000; }

struct OrderSpec {
  OrderId id{0};
  Side side{Side::kBuy};
  OrderType type{OrderType::kLimit};
  Price price{0};
  Qty qty{0};
};

struct RecordingSink {
  std::vector<trading::MatchEvent> events;

  void OnMatchEvent(const trading::MatchEvent& event) {
    events.push_back(event);
  }

  void OnL2Delta(const trading::L2LevelDelta&) {}
};

BookSnapshotEvent SnapshotFromMatchcore(const MatchBook& book,
                                        TimestampNs ts_ns) {
  BookSnapshotEvent snapshot;
  snapshot.symbol = kSymbol;
  snapshot.ts_ns = ts_ns;
  const auto bids =
      book.ExportL2Snapshot(Side::kBuy, kMaxBookDepth);
  const auto asks =
      book.ExportL2Snapshot(Side::kSell, kMaxBookDepth);
  std::size_t index = 0;
  for (const auto& level : bids) {
    if (index >= kMaxBookDepth) {
      break;
    }
    snapshot.bids[index++] = BookLevel{level.price, level.new_total_qty};
  }
  snapshot.bid_count = static_cast<std::uint8_t>(index);
  index = 0;
  for (const auto& level : asks) {
    if (index >= kMaxBookDepth) {
      break;
    }
    snapshot.asks[index++] = BookLevel{level.price, level.new_total_qty};
  }
  snapshot.ask_count = static_cast<std::uint8_t>(index);
  return snapshot;
}

trading::OrderCommand MakeCommand(const OrderSpec& spec) {
  trading::OrderCommand command{};
  command.req_id = spec.id;
  command.cmd_type = trading::CmdType::kNewOrder;
  command.side = spec.side;
  command.order_type = spec.type;
  command.symbol_id = kSymbol;
  command.order_id = spec.id;
  command.account_id = kAccount;
  command.price = spec.price;
  command.qty = spec.qty;
  command.timestamp_ns = Ts(spec.id);
  return command;
}

Price ReservePriceFor(const OrderSpec& spec,
                      const BookSnapshotEvent& snapshot) {
  if (spec.type != OrderType::kMarket) {
    return spec.price;
  }
  if (spec.side == Side::kBuy) {
    Price max_ask = 0;
    for (std::size_t i = 0; i < snapshot.ask_count; ++i) {
      max_ask = std::max(max_ask, snapshot.asks[i].price);
    }
    return max_ask > 0 ? max_ask : Px(10.0);
  }
  Price min_bid = 0;
  for (std::size_t i = 0; i < snapshot.bid_count; ++i) {
    min_bid = min_bid == 0 ? snapshot.bids[i].price
                           : std::min(min_bid, snapshot.bids[i].price);
  }
  return min_bid > 0 ? min_bid : Px(10.0);
}

FeeConfig ZeroFeeConfig() {
  FeeConfig config{};
  config.commission_ppm = 0;
  config.min_commission = 0;
  config.stamp_tax_ppm = 0;
  config.transfer_fee_ppm = 0;
  return config;
}

void ExpectMonotonicFillPrices(const std::vector<L2Fill>& fills, Side side,
                               OrderId order_id) {
  for (std::size_t i = 1; i < fills.size(); ++i) {
    if (side == Side::kBuy) {
      ASSERT_GE(fills[i].fill_price, fills[i - 1].fill_price)
          << "order " << order_id << " fill " << i;
    } else {
      ASSERT_LE(fills[i].fill_price, fills[i - 1].fill_price)
          << "order " << order_id << " fill " << i;
    }
  }
}

struct CrossCheckResult {
  int orders{0};
  int matched_orders{0};
  int multi_level_orders{0};
  int multi_maker_same_price_orders{0};
  int zero_fill_orders{0};
  Qty total_filled_qty{0};
  Price total_fees{0};
};

std::vector<OrderSpec> DeterministicMixedStream() {
  const Price p0 = Px(10.00);
  const Price p1 = Px(10.01);
  const Price p2 = Px(10.02);
  const Price p3 = Px(10.03);
  const Price p4 = Px(10.04);
  const Price l1 = Px(9.99);
  const Price l2 = Px(9.98);

  return {
      // Build a two-sided book, including multiple makers at one price.
      {1, Side::kBuy, OrderType::kLimit, p0, 100},
      {2, Side::kBuy, OrderType::kLimit, p0, 50},
      {3, Side::kBuy, OrderType::kLimit, l1, 200},
      {4, Side::kBuy, OrderType::kLimit, l2, 300},
      {5, Side::kSell, OrderType::kLimit, p1, 80},
      {6, Side::kSell, OrderType::kLimit, p1, 70},
      {7, Side::kSell, OrderType::kLimit, p2, 120},
      {8, Side::kSell, OrderType::kLimit, p3, 200},
      {9, Side::kSell, OrderType::kLimit, p4, 60},
      // Buy sweep against two makers at p1 (aggregated same-price fills).
      {10, Side::kBuy, OrderType::kLimit, p2, 100},
      // Two-level buy sweep.
      {11, Side::kBuy, OrderType::kLimit, p2, 100},
      // Sell against two makers at p0.
      {12, Side::kSell, OrderType::kLimit, l1, 120},
      // Two-level sell sweep.
      {13, Side::kSell, OrderType::kLimit, l1, 60},
      // Multi-level buy sweep.
      {14, Side::kBuy, OrderType::kLimit, p3, 230},
      // IOC with no cross -> no fills and no rest.
      {15, Side::kBuy, OrderType::kIOC, p2, 100},
      // IOC partial fill with canceled remainder.
      {16, Side::kBuy, OrderType::kIOC, p3, 200},
      // IOC multi-level sell sweep with canceled remainder.
      {17, Side::kSell, OrderType::kIOC, l2, 500},
      // Replenish asks and bid for FOK tests.
      {18, Side::kSell, OrderType::kLimit, p1, 100},
      {19, Side::kSell, OrderType::kLimit, p2, 100},
      {20, Side::kBuy, OrderType::kLimit, l1, 100},
      // FOK succeeds on a single level.
      {21, Side::kBuy, OrderType::kFOK, p1, 50},
      // FOK succeeds across two levels.
      {22, Side::kBuy, OrderType::kFOK, p2, 150},
      // FOK fails when liquidity is insufficient.
      {23, Side::kBuy, OrderType::kFOK, p2, 200},
      // Rebuild both sides for market-order sweeps.
      {24, Side::kBuy, OrderType::kLimit, l2, 150},
      {25, Side::kBuy, OrderType::kLimit, p0, 60},
      {26, Side::kSell, OrderType::kLimit, p1, 100},
      {27, Side::kSell, OrderType::kLimit, p2, 120},
      {28, Side::kSell, OrderType::kLimit, p3, 80},
      // Market buy sweeps three ask levels.
      {29, Side::kBuy, OrderType::kMarket, 0, 250},
      // Market sell sweeps three bid levels.
      {30, Side::kSell, OrderType::kMarket, 0, 300},
      // Resting limit buy then sell hits it with partial remainder resting.
      {31, Side::kBuy, OrderType::kLimit, p2, 45},
      {32, Side::kSell, OrderType::kLimit, p0, 80},
      // Market sell with partial fill and canceled remainder.
      {33, Side::kSell, OrderType::kMarket, 0, 100},
      {34, Side::kBuy, OrderType::kLimit, l2, 70},
      {35, Side::kSell, OrderType::kLimit, l2, 50},
      // Market buy with partial fill and canceled remainder.
      {36, Side::kBuy, OrderType::kMarket, 0, 200},
  };
}

void RunCrossCheck(const std::vector<OrderSpec>& orders,
                   const FeeConfig& fee_config, Price initial_cash,
                   SettlementMode settlement_mode, bool allow_short,
                   CrossCheckResult& result) {
  MatchBook book{kSymbol};
  RecordingSink sink;
  L2QueueMatcher matcher;
  PortfolioConfig portfolio_config;
  portfolio_config.initial_cash = initial_cash;
  portfolio_config.settlement_mode = settlement_mode;
  portfolio_config.allow_short = allow_short;
  portfolio_config.fee_config = fee_config;
  SimPortfolio portfolio(portfolio_config);

  Int128 signed_notional = 0;
  Price total_fees = 0;

  for (const OrderSpec& spec : orders) {
    ++result.orders;
    const BookSnapshotEvent snapshot =
        SnapshotFromMatchcore(book, Ts(spec.id));

    const Price reserve_price = ReservePriceFor(spec, snapshot);
    ASSERT_EQ(portfolio.ReserveForOrder(spec.id, kSymbol, spec.side,
                                        reserve_price, spec.qty),
              RejectReason::kNone)
        << "order " << spec.id;

    sink.events.clear();
    const bool accepted = book.Process(MakeCommand(spec), sink);
    static_cast<void>(accepted);

    std::map<Price, Qty> matchcore_by_price;
    int raw_matchcore_trades = 0;
    for (const auto& event : sink.events) {
      const auto* trade = std::get_if<trading::TradeEvent>(&event);
      if (trade == nullptr || trade->taker_order_id != spec.id) {
        continue;
      }
      matchcore_by_price[trade->exec_price] += trade->exec_qty;
      ++raw_matchcore_trades;
    }

    const std::vector<L2Fill> l2_fills = matcher.ProcessNewOrder(
        spec.id, kSymbol, spec.side, spec.type, spec.price, spec.qty,
        snapshot);
    if (spec.type != OrderType::kLimit) {
      ASSERT_EQ(matcher.FindOrder(spec.id), nullptr) << "order " << spec.id;
    }
    ExpectMonotonicFillPrices(l2_fills, spec.side, spec.id);

    std::map<Price, Qty> matcher_by_price;
    Qty matcher_filled_qty = 0;
    for (const L2Fill& fill : l2_fills) {
      matcher_by_price[fill.fill_price] += fill.fill_qty;
      matcher_filled_qty += fill.fill_qty;
    }

    ASSERT_EQ(l2_fills.size(), matcher_by_price.size()) << "order " << spec.id;
    ASSERT_EQ(matcher_by_price.size(), matchcore_by_price.size())
        << "fill count mismatch for order " << spec.id;
    ASSERT_EQ(matcher_by_price, matchcore_by_price)
        << "fill price/qty mismatch for order " << spec.id;

    Qty matchcore_filled_qty = 0;
    for (const auto& [price, qty] : matchcore_by_price) {
      static_cast<void>(price);
      matchcore_filled_qty += qty;
    }
    ASSERT_EQ(matcher_filled_qty, matchcore_filled_qty) << "order " << spec.id;
    ASSERT_LE(matcher_filled_qty, spec.qty) << "order " << spec.id;

    result.total_filled_qty += matcher_filled_qty;
    if (matcher_filled_qty > 0) {
      ++result.matched_orders;
      if (matcher_by_price.size() > 1) {
        ++result.multi_level_orders;
      }
      if (raw_matchcore_trades > static_cast<int>(matchcore_by_price.size())) {
        ++result.multi_maker_same_price_orders;
      }
    } else {
      ++result.zero_fill_orders;
    }

    Qty portfolio_filled = 0;
    for (const L2Fill& fill : l2_fills) {
      FeeBreakdown fee{};
      ASSERT_TRUE(portfolio.ApplyFill(spec.id, fill.fill_price,
                                      fill.fill_qty, &fee))
          << "order " << spec.id;
      total_fees += fee.TotalFee();
      const Int128 notional = static_cast<Int128>(fill.fill_price) *
                              static_cast<Int128>(fill.fill_qty);
      signed_notional +=
          spec.side == Side::kBuy ? notional : -notional;
      portfolio_filled += fill.fill_qty;
      portfolio.UpdateMarkPrice(kSymbol, fill.fill_price);
    }
    if (portfolio_filled < spec.qty) {
      ASSERT_TRUE(portfolio.ReleaseOrder(spec.id)) << "order " << spec.id;
    }
    ASSERT_TRUE(portfolio.CheckInvariants()) << "order " << spec.id;
  }

  ASSERT_EQ(portfolio.FrozenCash(), 0);
  ASSERT_EQ(portfolio.AvailableCash(), portfolio.TotalCash());

  const backtest::Position* position = portfolio.FindPosition(kSymbol);
  const Qty total_qty = position == nullptr ? 0 : position->total_qty;
  const Price mark_px = position == nullptr ? 0 : position->mark_px;
  const Price total_cash = portfolio.TotalCash();
  const Price cash_delta = total_cash - initial_cash;

  const Int128 expected_equity =
      static_cast<Int128>(total_cash) +
      static_cast<Int128>(total_qty) * static_cast<Int128>(mark_px);
  ASSERT_EQ(static_cast<Int128>(portfolio.TotalEquity()), expected_equity);
  ASSERT_EQ(portfolio.TotalEquity(),
            static_cast<Price>(expected_equity));

  const Int128 expected_cash_delta =
      -signed_notional - static_cast<Int128>(total_fees);
  ASSERT_EQ(static_cast<Int128>(cash_delta), expected_cash_delta);
  result.total_fees += total_fees;

  ASSERT_TRUE(portfolio.CheckInvariants());
}

TEST(CrossCheckTest, MixedStreamFillAgreementAndZeroFeeConservation) {
  const auto orders = DeterministicMixedStream();
  const Price initial_cash = Px(1'000'000.00);
  CrossCheckResult result;

  RunCrossCheck(orders, ZeroFeeConfig(), initial_cash,
                SettlementMode::kTPlus0, true, result);

  EXPECT_EQ(result.orders, static_cast<int>(orders.size()));
  EXPECT_GT(result.matched_orders, 10);
  EXPECT_GT(result.multi_level_orders, 5);
  EXPECT_GT(result.multi_maker_same_price_orders, 0);
  EXPECT_GT(result.zero_fill_orders, 0);
  EXPECT_GT(result.total_filled_qty, 0);
}

TEST(CrossCheckTest, MixedStreamFillAgreementAndRealFeeConservation) {
  const auto orders = DeterministicMixedStream();
  const Price initial_cash = Px(1'000'000.00);
  CrossCheckResult result;
  const FeeConfig fee_config{};

  RunCrossCheck(orders, fee_config, initial_cash,
                SettlementMode::kTPlus0, true, result);

  EXPECT_EQ(result.orders, static_cast<int>(orders.size()));
  EXPECT_GT(result.matched_orders, 10);
  EXPECT_GT(result.multi_level_orders, 5);
  EXPECT_GT(result.multi_maker_same_price_orders, 0);
  EXPECT_GT(result.zero_fill_orders, 0);
  EXPECT_GT(result.total_filled_qty, 0);
  EXPECT_GT(result.total_fees, 0);
}

TEST(CrossCheckTest, ZeroFeeFlatRoundTripEquityEqualsInitialCash) {
  const Price price = Px(10.00);
  const std::vector<OrderSpec> orders = {
      {1, Side::kSell, OrderType::kLimit, price, 100},
      {2, Side::kBuy, OrderType::kLimit, price, 100},
      {3, Side::kBuy, OrderType::kLimit, price, 100},
      {4, Side::kSell, OrderType::kLimit, price, 100},
  };
  const Price initial_cash = Px(100'000.00);

  MatchBook book{kSymbol};
  RecordingSink sink;
  L2QueueMatcher matcher;
  PortfolioConfig config;
  config.initial_cash = initial_cash;
  config.settlement_mode = SettlementMode::kTPlus0;
  config.allow_short = true;
  config.fee_config = ZeroFeeConfig();
  SimPortfolio portfolio(config);

  Price last_fill_price = 0;
  for (const OrderSpec& spec : orders) {
    const BookSnapshotEvent snapshot =
        SnapshotFromMatchcore(book, Ts(spec.id));
    ASSERT_EQ(portfolio.ReserveForOrder(spec.id, kSymbol, spec.side,
                                        spec.price, spec.qty),
              RejectReason::kNone);
    sink.events.clear();
    ASSERT_TRUE(book.Process(MakeCommand(spec), sink));

    std::map<Price, Qty> matchcore_by_price;
    for (const auto& event : sink.events) {
      const auto* trade = std::get_if<trading::TradeEvent>(&event);
      if (trade == nullptr || trade->taker_order_id != spec.id) {
        continue;
      }
      matchcore_by_price[trade->exec_price] += trade->exec_qty;
    }

    const std::vector<L2Fill> l2_fills = matcher.ProcessNewOrder(
        spec.id, kSymbol, spec.side, spec.type, spec.price, spec.qty,
        snapshot);
    ExpectMonotonicFillPrices(l2_fills, spec.side, spec.id);
    std::map<Price, Qty> matcher_by_price;
    for (const L2Fill& fill : l2_fills) {
      matcher_by_price[fill.fill_price] += fill.fill_qty;
    }
    ASSERT_EQ(matcher_by_price, matchcore_by_price) << "order " << spec.id;

    Qty portfolio_filled = 0;
    for (const L2Fill& fill : l2_fills) {
      ASSERT_TRUE(portfolio.ApplyFill(spec.id, fill.fill_price,
                                      fill.fill_qty));
      portfolio_filled += fill.fill_qty;
      last_fill_price = fill.fill_price;
      portfolio.UpdateMarkPrice(kSymbol, last_fill_price);
    }
    if (portfolio_filled < spec.qty) {
      ASSERT_TRUE(portfolio.ReleaseOrder(spec.id));
    }
    ASSERT_TRUE(portfolio.CheckInvariants());
  }

  ASSERT_GT(last_fill_price, 0);
  const backtest::Position* position = portfolio.FindPosition(kSymbol);
  ASSERT_NE(position, nullptr);
  EXPECT_EQ(position->total_qty, 0);
  EXPECT_EQ(position->mark_px, price);
  EXPECT_EQ(portfolio.TotalCash(), initial_cash);
  EXPECT_EQ(portfolio.TotalEquity(), initial_cash);
  EXPECT_EQ(portfolio.TotalEquity(),
            portfolio.TotalCash() +
                position->total_qty * position->mark_px);
}

}  // namespace
