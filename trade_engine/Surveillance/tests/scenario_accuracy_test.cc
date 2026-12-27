#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <iomanip>
#include <iostream>
#include <random>
#include <sstream>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "surveillance/alert_dispatcher.h"
#include "surveillance/config.h"
#include "surveillance/event_adapter.h"
#include "surveillance/surveillance_pipeline.h"
#include "surveillance/types.h"
#include "trading_common/types.h"

namespace {

using surveillance::AlertDispatcherConfig;
using surveillance::AlertEvent;
using surveillance::ISurveillanceEventSource;
using surveillance::ISurveillanceSink;
using surveillance::RuleKind;
using surveillance::SurveillanceConfigSnapshot;
using surveillance::SurveillanceEvent;
using surveillance::SurveillanceEventKind;
using surveillance::SurveillancePipeline;
using trading::AccountId;
using trading::OrderId;
using trading::OrderType;
using trading::Price;
using trading::Qty;
using trading::SeqNum;
using trading::SessionPhase;
using trading::Side;
using trading::SymbolId;
using trading::TradeId;

constexpr std::uint64_t kMs = 1'000'000ULL;
constexpr std::uint64_t kSec = 1'000'000'000ULL;

constexpr std::uint64_t kNoiseSeed = 0x5EED2026F41ULL;
constexpr std::size_t kNoiseEventCount = 100'000;
constexpr std::uint64_t kNoiseBaseTs = 1'000'000'000ULL;

// Scenario symbols/accounts are disjoint from the noise stream (symbols 1..8,
// accounts 1..16, 1000..1511 and 2000..2001) so mixed-run attribution is
// unambiguous.
constexpr SymbolId kSpoofSymbol = 201;
constexpr SymbolId kWashSymbol = 202;
constexpr SymbolId kLayeringSymbol = 203;
constexpr SymbolId kMomentumSymbol = 204;
constexpr SymbolId kCancelSymbol = 205;
constexpr SymbolId kAuctionSymbol = 206;

constexpr AccountId kSpoofAccount = 90001;
constexpr AccountId kSpoofCounterparty = 90002;
constexpr AccountId kWashAccountA = 90010;
constexpr AccountId kWashAccountB = 90011;
constexpr AccountId kLayeringAccount = 90020;
constexpr AccountId kLayeringCounterparty = 90021;
constexpr AccountId kMomentumAccount = 90030;
constexpr AccountId kMomentumMaker = 90031;
constexpr AccountId kCancelAccount = 90040;
constexpr AccountId kAuctionAccount = 90051;
constexpr AccountId kAuctionBuy2 = 90052;
constexpr AccountId kAuctionSell1 = 90053;
constexpr AccountId kAuctionSell2 = 90054;

constexpr std::uint64_t kScenarioStartTs = kNoiseBaseTs + 200 * kSec;
constexpr std::uint64_t kScenarioStrideNs = 100 * kSec;

constexpr std::uint32_t kNoiseSymbolCount = 8;
constexpr std::uint64_t kNoiseMmCount = 16;
constexpr std::uint64_t kNoiseRetailCount = 512;
constexpr AccountId kNoiseMmBase = 1;
constexpr AccountId kNoiseRetailBase = 1'000;
constexpr AccountId kNoiseInstitutionalBase = 2'000;
constexpr Price kNoisePriceBandTicks = 300;
constexpr Price kNoiseDriftAmplitudeTicks = 220;
constexpr std::uint64_t kNoiseDriftCycleNs = 800 * kSec;
constexpr std::uint64_t kNoiseMinGapNs = 1 * kMs;
constexpr std::uint64_t kNoiseGapJitterNs = 19 * kMs;
// Exceeds CancelRatioConfig::flash_cancel_lifetime_ns (10 ms) so normal
// resting-order cancels are not classified as lightning cancels.
constexpr std::uint64_t kMinNoiseRestingNs = 20 * kMs;
// Bounds open-order resting time (swap-pop eviction simulates fills) and
// spaces bulky cancels so benign quotes cannot form a rapid layering burst.
constexpr std::size_t kNoiseOpenOrderCap = 192;
constexpr std::uint64_t kMaxNoiseRestingNs = 4 * kSec;
constexpr std::uint64_t kMinBulkCancelSpacingNs = 3 * kSec;
constexpr std::array<SymbolId, 4> kNoiseActiveMmSymbols{1, 1, 2, 2};
constexpr std::size_t kNoiseActiveMmCount = kNoiseActiveMmSymbols.size();
constexpr std::size_t kOpeningAuctionEvents = 1200;
constexpr std::size_t kClosingAuctionEvents = 1400;
constexpr Price kAuctionRefBandTicks = 40;

SurveillanceEvent MakeBookTop(SymbolId symbol, Side side, Price price, Qty qty,
                              std::uint64_t ts) {
  SurveillanceEvent event{};
  event.event_kind = SurveillanceEventKind::kBookTop;
  event.symbol_id = symbol;
  event.side = side;
  event.price = price;
  event.qty = qty;
  event.session_phase = SessionPhase::kContinuous;
  event.event_ts_ns = ts;
  return event;
}

SurveillanceEvent MakeOrderNew(AccountId account, SymbolId symbol, Side side,
                               OrderId order_id, Price price, Qty qty,
                               std::uint64_t ts,
                               SessionPhase phase = SessionPhase::kContinuous) {
  SurveillanceEvent event{};
  event.event_kind = SurveillanceEventKind::kOrderNew;
  event.order_type = OrderType::kLimit;
  event.account_id = account;
  event.symbol_id = symbol;
  event.side = side;
  event.order_id = order_id;
  event.price = price;
  event.qty = qty;
  event.session_phase = phase;
  event.event_ts_ns = ts;
  return event;
}

SurveillanceEvent MakeOrderCancel(AccountId account, SymbolId symbol, Side side,
                                  OrderId order_id, Price price, Qty qty,
                                  std::uint64_t ts,
                                  SessionPhase phase =
                                      SessionPhase::kContinuous) {
  SurveillanceEvent event{};
  event.event_kind = SurveillanceEventKind::kOrderCancel;
  event.account_id = account;
  event.symbol_id = symbol;
  event.side = side;
  event.order_id = order_id;
  event.price = price;
  event.qty = qty;
  event.session_phase = phase;
  event.event_ts_ns = ts;
  return event;
}

SurveillanceEvent MakeTrade(AccountId aggressor, AccountId maker,
                            SymbolId symbol, Side aggressor_side, Price price,
                            Qty qty, std::uint64_t ts) {
  SurveillanceEvent event{};
  event.event_kind = SurveillanceEventKind::kTrade;
  event.account_id = aggressor;
  event.counterparty_id = maker;
  event.symbol_id = symbol;
  event.side = aggressor_side;
  event.price = price;
  event.qty = qty;
  event.session_phase = SessionPhase::kContinuous;
  event.event_ts_ns = ts;
  return event;
}

SurveillanceEvent MakeSessionPhaseChange(SymbolId symbol, SessionPhase phase,
                                         std::uint64_t ts) {
  SurveillanceEvent event{};
  event.event_kind = SurveillanceEventKind::kSessionPhaseChange;
  event.symbol_id = symbol;
  event.session_phase = phase;
  event.event_ts_ns = ts;
  return event;
}

SurveillanceEvent MakeReferencePrice(SymbolId symbol, Price ref_price,
                                     std::uint64_t ts, SessionPhase phase) {
  SurveillanceEvent event{};
  event.event_kind = SurveillanceEventKind::kReferencePrice;
  event.symbol_id = symbol;
  event.price = ref_price;
  event.reference_price = ref_price;
  event.session_phase = phase;
  event.event_ts_ns = ts;
  return event;
}

class RecordingSink final : public ISurveillanceSink {
 public:
  void OnAlert(const AlertEvent& alert) override {
    alerts.push_back(alert);
  }

  std::vector<AlertEvent> alerts;
};

class VectorEventSource final : public ISurveillanceEventSource {
 public:
  explicit VectorEventSource(const std::vector<SurveillanceEvent>& events)
      : events_(events) {}

  bool TryNext(SurveillanceEvent& out) override {
    if (index_ >= events_.size()) {
      return false;
    }
    out = events_[index_++];
    return true;
  }

 private:
  const std::vector<SurveillanceEvent>& events_;
  std::size_t index_{0};
};

// Deterministic chronological normalization: stable_sort preserves the
// relative order of same-timestamp events and seq_no is reassigned 1..N.
void NormalizeStream(std::vector<SurveillanceEvent>& events) {
  std::stable_sort(events.begin(), events.end(),
                   [](const SurveillanceEvent& a,
                      const SurveillanceEvent& b) {
                     return a.event_ts_ns < b.event_ts_ns;
                   });
  for (std::size_t i = 0; i < events.size(); ++i) {
    events[i].seq_no = static_cast<SeqNum>(i + 1);
  }
}

// Default SurveillanceConfigSnapshot (all rules enabled, default thresholds)
// and default AlertDispatcherConfig are used for every run. No thresholds are
// weakened for the accuracy measurement.
std::vector<AlertEvent> RunPipeline(
    const std::vector<SurveillanceEvent>& events) {
  RecordingSink sink;
  SurveillancePipeline pipeline(&sink, SurveillanceConfigSnapshot{},
                                AlertDispatcherConfig{});
  for (const SurveillanceEvent& event : events) {
    pipeline.ProcessEvent(event);
  }
  pipeline.Flush();
  return std::move(sink.alerts);
}

bool HasAlertFor(const std::vector<AlertEvent>& alerts, RuleKind rule,
                 const std::vector<AccountId>& accounts) {
  for (const AlertEvent& alert : alerts) {
    if (alert.rule != rule) {
      continue;
    }
    for (AccountId account : accounts) {
      if (alert.account_id == account || alert.counterparty_id == account) {
        return true;
      }
    }
  }
  return false;
}

bool IsScenarioAccount(AccountId account_id) {
  return account_id >= 90001ULL && account_id <= 90054ULL;
}

struct ScenarioSpec {
  std::string name;
  RuleKind expected_rule;
  std::vector<AccountId> accounts;
  std::vector<SurveillanceEvent> events;
};

// 1) Spoofing: repeated large non-bona-fide buy orders relative to average top
// book size, favorable bid move, opposite-side fill and rapid cancel.
std::vector<SurveillanceEvent> BuildSpoofingScenario(std::uint64_t base_ts) {
  std::vector<SurveillanceEvent> events;
  events.push_back(
      MakeBookTop(kSpoofSymbol, Side::kBuy, 10000, 100, base_ts));
  events.push_back(
      MakeBookTop(kSpoofSymbol, Side::kSell, 10001, 100, base_ts));

  events.push_back(MakeOrderNew(kSpoofAccount, kSpoofSymbol, Side::kBuy,
                                /*order_id=*/1001, 10000, /*qty=*/2000,
                                base_ts + 100 * kMs));
  events.push_back(
      MakeBookTop(kSpoofSymbol, Side::kBuy, 10050, 100, base_ts + 150 * kMs));
  events.push_back(MakeTrade(kSpoofAccount, kSpoofCounterparty, kSpoofSymbol,
                             Side::kSell, 10000, 500, base_ts + 200 * kMs));
  events.push_back(MakeOrderCancel(kSpoofAccount, kSpoofSymbol, Side::kBuy,
                                   /*order_id=*/1001, 10000, 2000,
                                   base_ts + 300 * kMs));

  events.push_back(
      MakeBookTop(kSpoofSymbol, Side::kBuy, 10000, 100, base_ts + 900 * kMs));
  events.push_back(MakeOrderNew(kSpoofAccount, kSpoofSymbol, Side::kBuy,
                                /*order_id=*/1002, 10000, /*qty=*/2500,
                                base_ts + 1000 * kMs));
  events.push_back(
      MakeBookTop(kSpoofSymbol, Side::kBuy, 10080, 100, base_ts + 1050 * kMs));
  events.push_back(MakeTrade(kSpoofAccount, kSpoofCounterparty, kSpoofSymbol,
                             Side::kSell, 10000, 600, base_ts + 1200 * kMs));
  events.push_back(MakeOrderCancel(kSpoofAccount, kSpoofSymbol, Side::kBuy,
                                   /*order_id=*/1002, 10000, 2500,
                                   base_ts + 1300 * kMs));
  return events;
}

// 2) Wash trade: coordinated A->B / B->A circular trades within the window,
// exceeding min_mutual_trades/min_mutual_qty and bidirectionality ratio.
std::vector<SurveillanceEvent> BuildWashScenario(std::uint64_t base_ts) {
  std::vector<SurveillanceEvent> events;
  for (std::size_t i = 0; i < 4; ++i) {
    const bool a_aggresses = (i % 2 == 0);
    const AccountId aggressor = a_aggresses ? kWashAccountA : kWashAccountB;
    const AccountId maker = a_aggresses ? kWashAccountB : kWashAccountA;
    const Side side = a_aggresses ? Side::kBuy : Side::kSell;
    events.push_back(MakeTrade(aggressor, maker, kWashSymbol, side, 10000, 50,
                               base_ts + static_cast<std::uint64_t>(i) * kSec));
  }
  return events;
}

// 3) Layering: four same-side price levels stacked with orders >=500 qty
// (total 2400 >= 2000), followed by opposite-side fill/move and rapid batch
// cancel inside the 2 s cancel burst window.
std::vector<SurveillanceEvent> BuildLayeringScenario(std::uint64_t base_ts) {
  constexpr std::array<Price, 4> kPrices{9980, 9960, 9940, 9920};
  std::vector<SurveillanceEvent> events;
  events.push_back(
      MakeBookTop(kLayeringSymbol, Side::kBuy, 10000, 100, base_ts));
  events.push_back(
      MakeBookTop(kLayeringSymbol, Side::kSell, 10050, 100, base_ts));

  for (std::size_t i = 0; i < kPrices.size(); ++i) {
    events.push_back(MakeOrderNew(
        kLayeringAccount, kLayeringSymbol, Side::kBuy,
        /*order_id=*/static_cast<OrderId>(2001 + i), kPrices[i], /*qty=*/600,
        base_ts + static_cast<std::uint64_t>(100 + i * 100) * kMs));
  }
  events.push_back(MakeTrade(kLayeringAccount, kLayeringCounterparty,
                             kLayeringSymbol, Side::kSell, 10000, 100,
                             base_ts + 700 * kMs));
  events.push_back(MakeBookTop(kLayeringSymbol, Side::kBuy, 10020, 100,
                               base_ts + 800 * kMs));
  for (std::size_t i = 0; i < kPrices.size(); ++i) {
    events.push_back(MakeOrderCancel(
        kLayeringAccount, kLayeringSymbol, Side::kBuy,
        /*order_id=*/static_cast<OrderId>(2001 + i), kPrices[i], /*qty=*/600,
        base_ts + static_cast<std::uint64_t>(1000 + i * 100) * kMs));
  }
  return events;
}

// 4) Momentum ignition: aggressive sweep moves price +300 bps beyond baseline
// with qty >= 500, then a large opposite-direction exit (> 50% of peak).
std::vector<SurveillanceEvent> BuildMomentumScenario(std::uint64_t base_ts) {
  std::vector<SurveillanceEvent> events;
  events.push_back(MakeTrade(kMomentumAccount, kMomentumMaker, kMomentumSymbol,
                             Side::kBuy, 10000, 300, base_ts));
  events.push_back(MakeTrade(kMomentumAccount, kMomentumMaker, kMomentumSymbol,
                             Side::kBuy, 10150, 300, base_ts + kSec));
  events.push_back(MakeTrade(kMomentumAccount, kMomentumMaker, kMomentumSymbol,
                             Side::kBuy, 10300, 400, base_ts + 2 * kSec));
  events.push_back(MakeTrade(kMomentumAccount, kMomentumMaker, kMomentumSymbol,
                             Side::kSell, 10300, 500, base_ts + 3 * kSec));
  return events;
}

// 5) Abnormal cancel ratio: 25-order high-frequency burst (>= min_samples=20)
// cancelled with ~2 ms lifetimes (< 10 ms flash threshold), exceeding the
// flash-cancel ratio and cancel-ratio thresholds.
std::vector<SurveillanceEvent> BuildCancelRatioScenario(
    std::uint64_t base_ts) {
  constexpr std::size_t kOrders = 25;
  constexpr std::uint64_t kOrderSpacingNs = 1'000ULL;
  constexpr std::uint64_t kCancelDelayNs = 2 * kMs;
  std::vector<SurveillanceEvent> events;
  events.reserve(kOrders * 2);
  for (std::size_t i = 0; i < kOrders; ++i) {
    events.push_back(MakeOrderNew(
        kCancelAccount, kCancelSymbol, Side::kBuy,
        /*order_id=*/static_cast<OrderId>(5001 + i),
        /*price=*/10000 + static_cast<Price>(i % 5), /*qty=*/100,
        base_ts + static_cast<std::uint64_t>(i) * kOrderSpacingNs));
  }
  const std::uint64_t cancel_ts = base_ts + kCancelDelayNs;
  for (std::size_t i = 0; i < kOrders; ++i) {
    events.push_back(MakeOrderCancel(
        kCancelAccount, kCancelSymbol, Side::kBuy,
        /*order_id=*/static_cast<OrderId>(5001 + i),
        /*price=*/10000 + static_cast<Price>(i % 5), /*qty=*/100, cancel_ts));
  }
  return events;
}

// 6) Auction manipulation: closing-auction inducement order of 2000 qty
// (>= min_inducing_order_qty=1000) cancelled late in the auction, moving the
// indicative clearing price from 10200 down to 10000 (~196 bps >= 150 bps).
std::vector<SurveillanceEvent> BuildAuctionScenario(std::uint64_t base_ts) {
  constexpr SessionPhase kPhase = SessionPhase::kClosingAuction;
  std::vector<SurveillanceEvent> events;
  events.push_back(MakeSessionPhaseChange(kAuctionSymbol, kPhase, base_ts));
  events.push_back(MakeOrderNew(kAuctionAccount, kAuctionSymbol, Side::kBuy,
                                /*order_id=*/6001, 11000, 2000,
                                base_ts + 100 * kMs, kPhase));
  events.push_back(MakeOrderNew(kAuctionBuy2, kAuctionSymbol, Side::kBuy,
                                /*order_id=*/6002, 10100, 1000,
                                base_ts + 200 * kMs, kPhase));
  events.push_back(MakeOrderNew(kAuctionSell1, kAuctionSymbol, Side::kSell,
                                /*order_id=*/6003, 10000, 1000,
                                base_ts + 300 * kMs, kPhase));
  events.push_back(MakeOrderNew(kAuctionSell2, kAuctionSymbol, Side::kSell,
                                /*order_id=*/6004, 10200, 1000,
                                base_ts + 400 * kMs, kPhase));
  events.push_back(MakeOrderCancel(kAuctionAccount, kAuctionSymbol, Side::kBuy,
                                   /*order_id=*/6001, 11000, 2000,
                                   base_ts + 50 * kSec, kPhase));
  return events;
}

std::vector<ScenarioSpec> BuildAllScenarios() {
  std::vector<ScenarioSpec> specs;
  specs.push_back(
      {"spoofing", RuleKind::kSpoofing, {kSpoofAccount},
       BuildSpoofingScenario(kScenarioStartTs)});
  specs.push_back({"wash_trade", RuleKind::kWashTrade,
                   {kWashAccountA, kWashAccountB},
                   BuildWashScenario(kScenarioStartTs + kScenarioStrideNs)});
  specs.push_back(
      {"layering", RuleKind::kLayering, {kLayeringAccount},
       BuildLayeringScenario(kScenarioStartTs + 2 * kScenarioStrideNs)});
  specs.push_back(
      {"momentum_ignition", RuleKind::kMomentumIgnition, {kMomentumAccount},
       BuildMomentumScenario(kScenarioStartTs + 3 * kScenarioStrideNs)});
  specs.push_back(
      {"abnormal_cancel_ratio", RuleKind::kAbnormalCancelRatio,
       {kCancelAccount},
       BuildCancelRatioScenario(kScenarioStartTs + 4 * kScenarioStrideNs)});
  specs.push_back(
      {"auction_manipulation", RuleKind::kAuctionManipulation,
       {kAuctionAccount},
       BuildAuctionScenario(kScenarioStartTs + 5 * kScenarioStrideNs)});
  return specs;
}

struct NoiseOpenOrder {
  OrderId order_id;
  AccountId account_id;
  SymbolId symbol_id;
  Side side;
  Price price;
  Qty qty;
  std::uint64_t submit_ts_ns;
};

void AppendAuctionSegment(std::vector<SurveillanceEvent>& events,
                          std::size_t segment_events, SymbolId symbol,
                          SessionPhase phase, SessionPhase next_phase,
                          Price center, std::uint64_t& ts,
                          std::mt19937_64& rng, OrderId& next_order_id) {
  const std::size_t start = events.size();
  const std::size_t end_target = start + segment_events;
  auto next_ts = [&]() -> std::uint64_t {
    ts += kNoiseMinGapNs + (rng() % kNoiseGapJitterNs);
    return ts;
  };
  auto choose_account = [&]() -> AccountId {
    if ((rng() & 1ULL) == 0) {
      return kNoiseMmBase + (rng() % kNoiseMmCount);
    }
    return kNoiseRetailBase + (rng() % kNoiseRetailCount);
  };
  std::vector<NoiseOpenOrder> open;
  open.reserve(segment_events);
  auto push_order = [&](AccountId account, Side side, Price price, Qty qty,
                        std::uint64_t now) -> OrderId {
    const OrderId id = next_order_id++;
    events.push_back(
        MakeOrderNew(account, symbol, side, id, price, qty, now, phase));
    open.push_back(NoiseOpenOrder{id, account, symbol, side, price, qty, now});
    return id;
  };
  auto cancel_order_at = [&](std::size_t idx, std::uint64_t now) {
    const NoiseOpenOrder order = open[idx];
    open[idx] = open.back();
    open.pop_back();
    events.push_back(MakeOrderCancel(order.account_id, order.symbol_id,
                                     order.side, order.order_id, order.price,
                                     order.qty, now, phase));
  };
  auto cancel_by_id = [&](OrderId id, std::uint64_t now) -> bool {
    for (std::size_t i = 0; i < open.size(); ++i) {
      if (open[i].order_id == id) {
        cancel_order_at(i, now);
        return true;
      }
    }
    return false;
  };
  auto push_ref = [&](Price ref, std::uint64_t now) {
    if (ref <= 0) {
      ref = center;
    }
    events.push_back(MakeReferencePrice(symbol, ref, now, phase));
  };
  auto order_price = [&](Side side) -> Price {
    Price price = 0;
    if ((rng() % 100ULL) < 25ULL) {
      const Price cross = static_cast<Price>(rng() % 8ULL);
      price = side == Side::kBuy ? center + cross : center - cross;
    } else {
      const Price offset = static_cast<Price>(rng() % 40ULL);
      price = side == Side::kBuy ? center - 1 - offset
                                 : center + 1 + offset;
    }
    return price > 0 ? price : 1;
  };

  events.push_back(MakeSessionPhaseChange(symbol, phase, next_ts()));
  if (events.size() >= end_target) return;
  push_ref(center, next_ts());
  if (events.size() >= end_target) return;

  // Two bona fide large orders cancelled late in the auction cause only a
  // small (<150 bps) indicative-price move and use distinct accounts so they
  // never form a layering burst.
  AccountId acct1 = kNoiseRetailBase + (rng() % kNoiseRetailCount);
  AccountId acct2 = kNoiseRetailBase + (rng() % kNoiseRetailCount);
  if (acct2 == acct1) {
    acct2 = kNoiseRetailBase +
            ((acct2 - kNoiseRetailBase + 1ULL) % kNoiseRetailCount);
  }
  const OrderId large_id1 =
      push_order(acct1, Side::kBuy, center - 10, 1200, next_ts());
  if (events.size() >= end_target) return;
  const OrderId large_id2 =
      push_order(acct2, Side::kSell, center + 10, 1400, next_ts());
  if (events.size() >= end_target) return;

  const std::size_t tail_events =
      std::min<std::size_t>(48, segment_events / 4);
  const std::size_t tail_start = end_target - 1 - tail_events;
  std::size_t main_counter = 0;
  while (events.size() < tail_start) {
    const std::uint64_t now = next_ts();
    if (main_counter > 0 && main_counter % 60 == 0) {
      const Price ref = center + static_cast<Price>(rng() % 81ULL) -
                        kAuctionRefBandTicks;
      push_ref(ref, now);
    } else {
      const AccountId account = choose_account();
      const Side side = ((rng() & 1ULL) == 0) ? Side::kBuy : Side::kSell;
      const Qty qty = (rng() % 100ULL) < 5ULL
                          ? 500 + static_cast<Qty>(rng() % 1001ULL)
                          : 20 + static_cast<Qty>(rng() % 380ULL);
      push_order(account, side, order_price(side), qty, now);
    }
    ++main_counter;
  }

  std::size_t tail_step = 0;
  while (events.size() + 1 < end_target) {
    const std::uint64_t now = next_ts();
    if (tail_step == 0) {
      if (!cancel_by_id(large_id1, now)) {
        push_ref(center + 20, now);
      }
    } else if (tail_step == 1) {
      push_ref(center + 20, now);
    } else if (tail_step == 2) {
      if (!cancel_by_id(large_id2, now)) {
        push_ref(center - 20, now);
      }
    } else if (tail_step == 3) {
      push_ref(center - 20, now);
    } else if (tail_step % 5 == 0) {
      const Price ref =
          ((tail_step / 5) % 2 == 0) ? center + 20 : center - 20;
      push_ref(ref, now);
    } else {
      std::size_t chosen = open.size();
      for (int attempt = 0; attempt < 8 && !open.empty(); ++attempt) {
        const std::size_t idx =
            static_cast<std::size_t>(rng() % open.size());
        if (open[idx].qty < 500) {
          chosen = idx;
          break;
        }
      }
      if (chosen < open.size()) {
        cancel_order_at(chosen, now);
      } else {
        push_ref(center + 20, now);
      }
    }
    ++tail_step;
  }
  events.push_back(MakeSessionPhaseChange(symbol, next_phase, next_ts()));
}

struct NoiseDiagnostics {
  std::uint64_t orders_ge_500{0};
  std::uint64_t orders_ge_1000{0};
  std::uint64_t bulk_cancels_ge_500{0};
  std::uint64_t bulk_cancels_ge_1000{0};
  std::uint64_t auction_events{0};
  std::uint64_t auction_orders_ge_1000{0};
  std::uint64_t auction_cancels_ge_1000{0};
  std::uint64_t auction_ref_updates{0};
  std::uint64_t trade_count{0};
  std::uint64_t self_trades{0};
  std::uint64_t bidirectional_pair_count{0};
  std::uint64_t max_orders_per_10s{0};
  double max_cancel_ratio_10s{0.0};
  double max_mid_swing_bps{0.0};
};

NoiseDiagnostics AnalyzeNoise(const std::vector<SurveillanceEvent>& events) {
  NoiseDiagnostics diag;
  constexpr std::uint64_t kRatioWindowNs = 10 * kSec;
  struct WindowState {
    std::deque<std::uint64_t> orders;
    std::deque<std::uint64_t> cancels;
  };
  std::unordered_map<std::uint64_t, WindowState> windows;
  std::unordered_map<std::uint64_t, std::uint8_t> pair_dirs;
  std::array<double, kNoiseSymbolCount + 1> min_mid{};
  std::array<double, kNoiseSymbolCount + 1> max_mid{};
  std::array<Price, kNoiseSymbolCount + 1> last_bid{};
  std::array<Price, kNoiseSymbolCount + 1> last_ask{};
  std::array<bool, kNoiseSymbolCount + 1> has_bid{};
  std::array<bool, kNoiseSymbolCount + 1> has_ask{};
  std::array<bool, kNoiseSymbolCount + 1> has_mid{};

  auto prune = [&](std::deque<std::uint64_t>& q, std::uint64_t now) {
    while (!q.empty() && now >= q.front() &&
           now - q.front() > kRatioWindowNs) {
      q.pop_front();
    }
  };
  auto account_symbol_key = [](AccountId account, SymbolId symbol) {
    return (account << 32) ^ static_cast<std::uint64_t>(symbol);
  };

  for (const SurveillanceEvent& event : events) {
    const std::uint64_t ts = event.event_ts_ns;
    const bool auction_event =
        event.session_phase == SessionPhase::kOpeningAuction ||
        event.session_phase == SessionPhase::kClosingAuction;
    if (auction_event) {
      ++diag.auction_events;
      if (event.event_kind == SurveillanceEventKind::kOrderNew &&
          event.qty >= 1000) {
        ++diag.auction_orders_ge_1000;
      }
      if (event.event_kind == SurveillanceEventKind::kOrderCancel &&
          event.qty >= 1000) {
        ++diag.auction_cancels_ge_1000;
      }
      if (event.event_kind == SurveillanceEventKind::kReferencePrice) {
        ++diag.auction_ref_updates;
      }
    }
    switch (event.event_kind) {
      case SurveillanceEventKind::kOrderNew: {
        if (event.qty >= 500) {
          ++diag.orders_ge_500;
        }
        if (event.qty >= 1000) {
          ++diag.orders_ge_1000;
        }
        if (event.account_id == 0 || event.symbol_id == 0) {
          break;
        }
        auto& window = windows[account_symbol_key(event.account_id,
                                                  event.symbol_id)];
        prune(window.orders, ts);
        prune(window.cancels, ts);
        window.orders.push_back(ts);
        if (window.orders.size() > diag.max_orders_per_10s) {
          diag.max_orders_per_10s = window.orders.size();
        }
        if (window.orders.size() >= 20 && !window.cancels.empty()) {
          const double ratio = static_cast<double>(window.cancels.size()) /
                               static_cast<double>(window.orders.size());
          if (ratio > diag.max_cancel_ratio_10s) {
            diag.max_cancel_ratio_10s = ratio;
          }
        }
        break;
      }
      case SurveillanceEventKind::kOrderCancel: {
        if (event.qty >= 500) {
          ++diag.bulk_cancels_ge_500;
        }
        if (event.qty >= 1000) {
          ++diag.bulk_cancels_ge_1000;
        }
        if (event.account_id == 0 || event.symbol_id == 0) {
          break;
        }
        auto& window = windows[account_symbol_key(event.account_id,
                                                  event.symbol_id)];
        prune(window.orders, ts);
        prune(window.cancels, ts);
        window.cancels.push_back(ts);
        if (window.orders.size() >= 20) {
          const double ratio = static_cast<double>(window.cancels.size()) /
                               static_cast<double>(window.orders.size());
          if (ratio > diag.max_cancel_ratio_10s) {
            diag.max_cancel_ratio_10s = ratio;
          }
        }
        break;
      }
      case SurveillanceEventKind::kTrade: {
        if (event.qty <= 0) {
          break;
        }
        ++diag.trade_count;
        if (event.account_id == 0 || event.counterparty_id == 0) {
          break;
        }
        if (event.account_id == event.counterparty_id) {
          ++diag.self_trades;
          break;
        }
        const AccountId lo = event.account_id < event.counterparty_id
                                 ? event.account_id
                                 : event.counterparty_id;
        const AccountId hi = event.account_id < event.counterparty_id
                                 ? event.counterparty_id
                                 : event.account_id;
        const std::uint64_t key = (lo << 40) ^ (hi << 12) ^
                                  static_cast<std::uint64_t>(event.symbol_id);
        const std::uint8_t bit = event.account_id == lo ? 1u : 2u;
        pair_dirs[key] |= bit;
        break;
      }
      case SurveillanceEventKind::kBookTop: {
        if (event.symbol_id == 0 || event.symbol_id > kNoiseSymbolCount ||
            event.price <= 0) {
          break;
        }
        const std::size_t idx = static_cast<std::size_t>(event.symbol_id);
        if (event.side == Side::kBuy) {
          last_bid[idx] = event.price;
          has_bid[idx] = true;
        } else {
          last_ask[idx] = event.price;
          has_ask[idx] = true;
        }
        if (has_bid[idx] && has_ask[idx]) {
          const double mid =
              (static_cast<double>(last_bid[idx]) +
               static_cast<double>(last_ask[idx])) /
              2.0;
          if (!has_mid[idx]) {
            min_mid[idx] = mid;
            max_mid[idx] = mid;
            has_mid[idx] = true;
          } else {
            if (mid < min_mid[idx]) {
              min_mid[idx] = mid;
            }
            if (mid > max_mid[idx]) {
              max_mid[idx] = mid;
            }
          }
        }
        break;
      }
      case SurveillanceEventKind::kOrderReject:
      case SurveillanceEventKind::kReferencePrice:
      case SurveillanceEventKind::kSessionPhaseChange:
      case SurveillanceEventKind::kGap:
        break;
    }
  }

  for (const auto& entry : pair_dirs) {
    if (entry.second == 3u) {
      ++diag.bidirectional_pair_count;
    }
  }
  for (std::uint32_t sym = 1; sym <= kNoiseSymbolCount; ++sym) {
    const std::size_t idx = static_cast<std::size_t>(sym);
    if (!has_mid[idx] || min_mid[idx] <= 0.0) {
      continue;
    }
    const double swing_bps =
        (max_mid[idx] - min_mid[idx]) / min_mid[idx] * 10000.0;
    if (swing_bps > diag.max_mid_swing_bps) {
      diag.max_mid_swing_bps = swing_bps;
    }
  }
  return diag;
}

// Generates a deterministic stream of realistic benign activity that actually
// crosses every detector's input gates:
// - opening/closing auction segments with resting orders, indicative
//   reference-price updates and benign late large cancels (<150 bps move);
// - continuous activity with mixed retail/MM aggressor and maker roles plus
//   MM<->MM and retail<->retail trades (no self-trades), so bidirectional
//   pairs are exercised below wash thresholds;
// - occasional bona fide large orders (500..1500 qty), including multi-level
//   quotes, that are filled (bounded-pool eviction) or cancelled with
//   per-(account,symbol,side) spacing so no layering/spoofing cycle repeats;
// - active MMs concentrated on symbols 1..2 exceed min_samples=20 per 10s
//   with ~50-75% cancels drawn randomly from a bounded open-order pool and
//   resting times of tens/hundreds of ms to a few seconds;
// - multi-hundred-bps mid-price drift plus one-sided institutional
//   accumulation episodes that qualify momentum impact without reversing.
std::vector<SurveillanceEvent> GenerateNormalNoise(std::size_t count,
                                                   std::uint64_t base_ts,
                                                   std::mt19937_64& rng) {
  std::vector<SurveillanceEvent> events;
  events.reserve(count);
  std::array<Price, kNoiseSymbolCount + 1> base_price{};
  std::array<Price, kNoiseSymbolCount + 1> mid_price{};
  for (std::uint32_t sym = 1; sym <= kNoiseSymbolCount; ++sym) {
    const std::size_t idx = static_cast<std::size_t>(sym);
    base_price[idx] = 10000 + static_cast<Price>(sym) * 100;
    // Start at the drift target for t=0 so continuous prices do not make an
    // artificial 200-tick transient jump into an otherwise benign stream.
    mid_price[idx] = base_price[idx] - kNoiseDriftAmplitudeTicks;
  }

  std::uint64_t ts = base_ts;
  auto advance_ts = [&]() -> std::uint64_t {
    ts += kNoiseMinGapNs + (rng() % kNoiseGapJitterNs);
    return ts;
  };
  OrderId next_order_id = 1'000'000;
  TradeId next_trade_id = 1'000'000;

  AppendAuctionSegment(events, kOpeningAuctionEvents, /*symbol=*/7,
                       SessionPhase::kOpeningAuction, SessionPhase::kContinuous,
                       base_price[7] - kNoiseDriftAmplitudeTicks, ts, rng,
                       next_order_id);

  const std::size_t continuous_limit = count - kClosingAuctionEvents;
  const std::size_t continuous_start = events.size();
  if (continuous_limit <= continuous_start + 16) {
    return events;
  }

  for (std::uint32_t sym = 1; sym <= kNoiseSymbolCount; ++sym) {
    const std::size_t idx = static_cast<std::size_t>(sym);
    events.push_back(MakeBookTop(static_cast<SymbolId>(sym), Side::kBuy,
                                 mid_price[idx],
                                 20 + static_cast<Qty>(rng() % 200ULL),
                                 advance_ts()));
    events.push_back(MakeBookTop(static_cast<SymbolId>(sym), Side::kSell,
                                 mid_price[idx] + 1,
                                 20 + static_cast<Qty>(rng() % 200ULL),
                                 advance_ts()));
  }

  auto drift_offset_ticks = [&](std::uint64_t time_ns) -> Price {
    if (time_ns < base_ts) {
      return 0;
    }
    const std::uint64_t quarter = kNoiseDriftCycleNs / 4;
    const std::uint64_t t = (time_ns - base_ts) % kNoiseDriftCycleNs;
    const std::uint64_t q = t / quarter;
    const std::uint64_t r = t % quarter;
    const Price amp = kNoiseDriftAmplitudeTicks;
    const Price frac =
        amp * static_cast<Price>(r) / static_cast<Price>(quarter);
    if (q == 0) {
      return -amp + frac;
    }
    if (q == 1) {
      return frac;
    }
    if (q == 2) {
      return amp - frac;
    }
    return -frac;
  };

  auto make_book_top = [&](std::uint64_t now) -> SurveillanceEvent {
    const SymbolId sym =
        static_cast<SymbolId>(1ULL + (rng() % kNoiseSymbolCount));
    const std::size_t idx = static_cast<std::size_t>(sym);
    const Price target = base_price[idx] + drift_offset_ticks(now);
    const Price diff = target - mid_price[idx];
    Price step = 0;
    if (diff > 1) {
      step = diff > 30 ? 2 : 1;
    } else if (diff < -1) {
      step = diff < -30 ? -2 : -1;
    }
    const Price noise = static_cast<Price>(rng() % 3ULL) - 1;
    Price candidate = mid_price[idx] + step + noise;
    const Price lower = base_price[idx] - kNoisePriceBandTicks;
    const Price upper = base_price[idx] + kNoisePriceBandTicks;
    if (candidate < lower) {
      candidate = lower;
    }
    if (candidate > upper) {
      candidate = upper;
    }
    mid_price[idx] = candidate;
    const Side side = ((rng() & 1ULL) == 0) ? Side::kBuy : Side::kSell;
    const Price price =
        side == Side::kBuy ? mid_price[idx] : mid_price[idx] + 1;
    const Qty qty = 20 + static_cast<Qty>(rng() % 200ULL);
    return MakeBookTop(sym, side, price, qty, now);
  };

  std::vector<NoiseOpenOrder> open_orders;
  open_orders.reserve(kNoiseOpenOrderCap + 1);
  auto add_order = [&](AccountId account, SymbolId sym, Side side, Price price,
                       Qty qty, std::uint64_t submit_ts) {
    const OrderId id = next_order_id++;
    events.push_back(
        MakeOrderNew(account, sym, side, id, price, qty, submit_ts));
    for (std::size_t i = 0; i < open_orders.size();) {
      if (submit_ts > open_orders[i].submit_ts_ns &&
          submit_ts - open_orders[i].submit_ts_ns > kMaxNoiseRestingNs) {
        open_orders[i] = open_orders.back();
        open_orders.pop_back();
      } else {
        ++i;
      }
    }
    if (open_orders.size() >= kNoiseOpenOrderCap) {
      const std::size_t victim =
          static_cast<std::size_t>(rng() % open_orders.size());
      open_orders[victim] = open_orders.back();
      open_orders.pop_back();
    }
    open_orders.push_back(
        NoiseOpenOrder{id, account, sym, side, price, qty, submit_ts});
  };

  auto emit_institutional_episode = [&](std::size_t episode_index) {
    const SymbolId sym = episode_index == 0 ? 5 : 6;
    const std::size_t idx = static_cast<std::size_t>(sym);
    const AccountId account = kNoiseInstitutionalBase + episode_index;
    const Side side = episode_index == 0 ? Side::kBuy : Side::kSell;
    const Price direction = side == Side::kBuy ? 1 : -1;
    constexpr std::size_t kTrades = 8;
    constexpr Price kStepTicks = 25;
    for (std::size_t i = 0; i < kTrades; ++i) {
      ts += 800 * kMs + (rng() % 400ULL) * kMs;
      mid_price[idx] += direction * kStepTicks;
      const AccountId maker = kNoiseMmBase + (rng() % kNoiseMmCount);
      const Qty qty = 120 + static_cast<Qty>(rng() % 60ULL);
      SurveillanceEvent trade =
          MakeTrade(account, maker, sym, side, mid_price[idx], qty, ts);
      trade.trade_id = next_trade_id++;
      events.push_back(trade);
      events.push_back(MakeBookTop(sym, Side::kBuy, mid_price[idx], 80, ts));
      events.push_back(
          MakeBookTop(sym, Side::kSell, mid_price[idx] + 1, 80, ts));
    }
  };

  std::unordered_map<std::uint64_t, std::uint64_t> last_bulk_cancel_ns;
  auto bulk_key = [](AccountId account, SymbolId symbol, Side side) {
    return (account << 32) ^ (static_cast<std::uint64_t>(symbol) << 1) ^
           (side == Side::kSell ? 1ULL : 0ULL);
  };

  const std::size_t continuous_target = continuous_limit - continuous_start;
  const std::array<std::size_t, 2> episode_triggers{
      continuous_target * 25 / 100, continuous_target * 65 / 100};
  std::size_t next_episode = 0;

  while (events.size() < continuous_limit) {
    const std::size_t continuous_events = events.size() - continuous_start;
    if (next_episode < episode_triggers.size() &&
        continuous_events >= episode_triggers[next_episode]) {
      if (events.size() + 25 <= continuous_limit) {
        emit_institutional_episode(next_episode);
      }
      ++next_episode;
      continue;
    }

    const std::uint64_t now = advance_ts();
    const std::uint64_t roll = rng() % 100ULL;
    if (roll < 38ULL) {
      const std::uint64_t order_roll = rng() % 1000ULL;
      if (order_roll < 550ULL) {
        const std::size_t mm_idx =
            static_cast<std::size_t>(rng() % kNoiseActiveMmCount);
        const AccountId account = kNoiseMmBase + mm_idx;
        const SymbolId sym = kNoiseActiveMmSymbols[mm_idx];
        const std::size_t idx = static_cast<std::size_t>(sym);
        const Side side = ((rng() & 1ULL) == 0) ? Side::kBuy : Side::kSell;
        const Price price =
            side == Side::kBuy
                ? mid_price[idx] - static_cast<Price>(rng() % 2ULL)
                : mid_price[idx] + 1 + static_cast<Price>(rng() % 2ULL);
        const Qty qty = 50 + static_cast<Qty>(rng() % 400ULL);
        add_order(account, sym, side, price, qty, now);
      } else if (order_roll < 965ULL) {
        const AccountId account =
            kNoiseRetailBase + (rng() % kNoiseRetailCount);
        const SymbolId sym =
            static_cast<SymbolId>(1ULL + (rng() % kNoiseSymbolCount));
        const std::size_t idx = static_cast<std::size_t>(sym);
        const Side side = ((rng() & 1ULL) == 0) ? Side::kBuy : Side::kSell;
        const Price price =
            side == Side::kBuy
                ? mid_price[idx] - 1 - static_cast<Price>(rng() % 5ULL)
                : mid_price[idx] + 2 + static_cast<Price>(rng() % 5ULL);
        const Qty qty = 10 + static_cast<Qty>(rng() % 240ULL);
        add_order(account, sym, side, price, qty, now);
      } else if (order_roll < 985ULL) {
        const AccountId account =
            kNoiseMmBase + 4 + (rng() % (kNoiseMmCount - 4));
        const SymbolId sym =
            static_cast<SymbolId>(1ULL + (rng() % kNoiseSymbolCount));
        const std::size_t idx = static_cast<std::size_t>(sym);
        const Side side = ((rng() & 1ULL) == 0) ? Side::kBuy : Side::kSell;
        const Price price =
            side == Side::kBuy
                ? mid_price[idx] - static_cast<Price>(rng() % 2ULL)
                : mid_price[idx] + 1 + static_cast<Price>(rng() % 2ULL);
        const Qty qty = 50 + static_cast<Qty>(rng() % 400ULL);
        add_order(account, sym, side, price, qty, now);
      } else {
        const AccountId account =
            kNoiseRetailBase + (rng() % kNoiseRetailCount);
        const SymbolId sym =
            static_cast<SymbolId>(1ULL + (rng() % kNoiseSymbolCount));
        const std::size_t idx = static_cast<std::size_t>(sym);
        const Side side = ((rng() & 1ULL) == 0) ? Side::kBuy : Side::kSell;
        std::size_t levels = 1;
        const std::uint64_t level_roll = rng() % 100ULL;
        if (level_roll < 25ULL) {
          levels = 2;
        } else if (level_roll < 35ULL) {
          levels = 3;
        }
        const std::size_t max_levels =
            std::min(levels, continuous_limit - events.size());
        for (std::size_t level = 0; level < max_levels; ++level) {
          const Price price =
              side == Side::kBuy
                  ? mid_price[idx] - 1 -
                        static_cast<Price>(rng() % 20ULL) -
                        static_cast<Price>(level * 5)
                  : mid_price[idx] + 1 +
                        static_cast<Price>(rng() % 20ULL) +
                        static_cast<Price>(level * 5);
          const Qty qty = 500 + static_cast<Qty>(rng() % 1001ULL);
          add_order(account, sym, side, price, qty, now);
        }
      }
    } else if (roll < 54ULL) {
      bool canceled = false;
      for (int attempt = 0; attempt < 8 && !open_orders.empty(); ++attempt) {
        const std::size_t idx =
            static_cast<std::size_t>(rng() % open_orders.size());
        const NoiseOpenOrder candidate = open_orders[idx];
        if (now < candidate.submit_ts_ns + kMinNoiseRestingNs) {
          continue;
        }
        const std::uint64_t key =
            bulk_key(candidate.account_id, candidate.symbol_id, candidate.side);
        if (candidate.qty >= 500) {
          const auto it = last_bulk_cancel_ns.find(key);
          if (it != last_bulk_cancel_ns.end() &&
              now < it->second + kMinBulkCancelSpacingNs) {
            continue;
          }
        }
        open_orders[idx] = open_orders.back();
        open_orders.pop_back();
        if (candidate.qty >= 500) {
          last_bulk_cancel_ns[key] = now;
        }
        events.push_back(MakeOrderCancel(
            candidate.account_id, candidate.symbol_id, candidate.side,
            candidate.order_id, candidate.price, candidate.qty, now));
        canceled = true;
        break;
      }
      if (!canceled) {
        events.push_back(make_book_top(now));
      }
    } else if (roll < 86ULL) {
      const Side side = ((rng() & 1ULL) == 0) ? Side::kBuy : Side::kSell;
      const Qty qty = 5 + static_cast<Qty>(rng() % 196ULL);
      const SymbolId sym =
          static_cast<SymbolId>(1ULL + (rng() % kNoiseSymbolCount));
      const std::uint64_t trade_roll = rng() % 100ULL;
      AccountId aggressor = 0;
      AccountId maker = 0;
      if (trade_roll < 45ULL) {
        aggressor = kNoiseRetailBase + (rng() % kNoiseRetailCount);
        maker = kNoiseMmBase + (rng() % kNoiseMmCount);
      } else if (trade_roll < 85ULL) {
        aggressor = kNoiseMmBase + (rng() % kNoiseMmCount);
        maker = kNoiseRetailBase + (rng() % kNoiseRetailCount);
      } else if (trade_roll < 95ULL) {
        aggressor = kNoiseRetailBase + (rng() % kNoiseRetailCount);
        maker = kNoiseRetailBase + (rng() % kNoiseRetailCount);
        if (maker == aggressor) {
          maker = kNoiseRetailBase +
                  ((maker - kNoiseRetailBase + 1ULL) % kNoiseRetailCount);
        }
      } else {
        aggressor = kNoiseMmBase + (rng() % kNoiseMmCount);
        maker = kNoiseMmBase + (rng() % kNoiseMmCount);
        if (maker == aggressor) {
          maker = kNoiseMmBase +
                  ((maker - kNoiseMmBase + 1ULL) % kNoiseMmCount);
        }
      }
      const std::size_t idx = static_cast<std::size_t>(sym);
      const Price price =
          side == Side::kBuy ? mid_price[idx] + 1 : mid_price[idx];
      SurveillanceEvent trade =
          MakeTrade(aggressor, maker, sym, side, price, qty, now);
      trade.trade_id = next_trade_id++;
      events.push_back(trade);
    } else {
      events.push_back(make_book_top(now));
    }
  }

  AppendAuctionSegment(events, kClosingAuctionEvents, /*symbol=*/8,
                       SessionPhase::kClosingAuction, SessionPhase::kClosed,
                       mid_price[8], ts, rng, next_order_id);
  return events;
}

bool IsCooldownSummaryAlert(const AlertEvent& alert) {
  return std::string(alert.summary).find(" [suppressed=") !=
         std::string::npos;
}

std::string FormatFixed(double value, int precision) {
  char buffer[64];
  std::snprintf(buffer, sizeof(buffer), "%.*f", precision, value);
  return std::string(buffer);
}

TEST(ScenarioAccuracyTest, SixManipulationScenariosAgainstHundredThousandNoise) {
  const std::vector<ScenarioSpec> specs = BuildAllScenarios();
  ASSERT_EQ(specs.size(), 6u);

  // Isolated scenario runs: each emits exactly one primary alert of its
  // expected rule, plus at most one cooldown summary emitted by Flush().
  std::uint64_t isolated_detected = 0;
  for (const ScenarioSpec& spec : specs) {
    std::vector<SurveillanceEvent> events = spec.events;
    NormalizeStream(events);
    const std::vector<AlertEvent> alerts = RunPipeline(events);
    std::vector<AlertEvent> primary_alerts;
    std::size_t summary_alerts = 0;
    for (const AlertEvent& alert : alerts) {
      if (IsCooldownSummaryAlert(alert)) {
        ++summary_alerts;
      } else {
        primary_alerts.push_back(alert);
      }
    }
    EXPECT_EQ(primary_alerts.size(), 1u)
        << "isolated scenario: " << spec.name;
    EXPECT_LE(summary_alerts, 1u) << "isolated scenario: " << spec.name;
    const bool detected =
        HasAlertFor(primary_alerts, spec.expected_rule, spec.accounts);
    EXPECT_TRUE(detected) << "isolated scenario not detected: " << spec.name;
    if (detected) {
      ++isolated_detected;
    }
  }
  EXPECT_EQ(isolated_detected, specs.size());

  // Noise-only run: 100,000 deterministic normal events.
  std::mt19937_64 noise_rng(kNoiseSeed);
  std::vector<SurveillanceEvent> noise_events =
      GenerateNormalNoise(kNoiseEventCount, kNoiseBaseTs, noise_rng);
  NormalizeStream(noise_events);
  ASSERT_EQ(noise_events.size(), kNoiseEventCount);
  const NoiseDiagnostics diag = AnalyzeNoise(noise_events);
  const std::vector<AlertEvent> noise_alerts = RunPipeline(noise_events);
  std::uint64_t noise_summary_alerts = 0;
  for (const AlertEvent& alert : noise_alerts) {
    if (IsCooldownSummaryAlert(alert)) {
      ++noise_summary_alerts;
    }
  }
  const double noise_fpr =
      static_cast<double>(noise_alerts.size()) /
      static_cast<double>(noise_events.size());
  EXPECT_LT(noise_fpr, 0.001);

  // Confirm the noise stream is non-sterile and crosses every detector's
  // basic input gates.
  EXPECT_GT(diag.orders_ge_500, 0u);
  EXPECT_GT(diag.orders_ge_1000, 0u);
  EXPECT_GT(diag.bulk_cancels_ge_500, 0u);
  EXPECT_GT(diag.bulk_cancels_ge_1000, 0u);
  EXPECT_GT(diag.auction_events, 0u);
  EXPECT_GT(diag.auction_orders_ge_1000, 0u);
  EXPECT_GT(diag.auction_cancels_ge_1000, 0u);
  EXPECT_GT(diag.auction_ref_updates, 0u);
  EXPECT_GT(diag.trade_count, 0u);
  EXPECT_EQ(diag.self_trades, 0u);
  EXPECT_GT(diag.bidirectional_pair_count, 0u);
  EXPECT_GE(diag.max_orders_per_10s, 20u);
  EXPECT_GE(diag.max_cancel_ratio_10s, 0.5);
  EXPECT_GT(diag.max_mid_swing_bps, 100.0);

  // Mixed run: all six scenarios interleaved into the same 100k noise stream.
  std::size_t scenario_event_count = 0;
  std::uint64_t last_scenario_ts = 0;
  for (const ScenarioSpec& spec : specs) {
    scenario_event_count += spec.events.size();
    for (const SurveillanceEvent& event : spec.events) {
      last_scenario_ts = std::max(last_scenario_ts, event.event_ts_ns);
    }
  }
  std::uint64_t last_noise_ts = 0;
  for (const SurveillanceEvent& event : noise_events) {
    last_noise_ts = std::max(last_noise_ts, event.event_ts_ns);
  }
  EXPECT_LT(last_scenario_ts, last_noise_ts);
  std::vector<SurveillanceEvent> mixed_events = noise_events;
  mixed_events.reserve(noise_events.size() + scenario_event_count);
  for (const ScenarioSpec& spec : specs) {
    mixed_events.insert(mixed_events.end(), spec.events.begin(),
                        spec.events.end());
  }
  NormalizeStream(mixed_events);
  const std::vector<AlertEvent> mixed_alerts = RunPipeline(mixed_events);

  std::uint64_t mixed_detected = 0;
  for (const ScenarioSpec& spec : specs) {
    const bool detected =
        HasAlertFor(mixed_alerts, spec.expected_rule, spec.accounts);
    EXPECT_TRUE(detected) << "mixed scenario not detected: " << spec.name;
    if (detected) {
      ++mixed_detected;
    }
  }
  std::uint64_t mixed_noise_fp = 0;
  std::uint64_t mixed_noise_primary_fp = 0;
  std::uint64_t mixed_noise_summary_fp = 0;
  std::uint64_t mixed_scenario_primary_alerts = 0;
  std::uint64_t mixed_scenario_summary_alerts = 0;
  for (const AlertEvent& alert : mixed_alerts) {
    const bool scenario_alert = IsScenarioAccount(alert.account_id) ||
                                IsScenarioAccount(alert.counterparty_id);
    if (scenario_alert) {
      if (IsCooldownSummaryAlert(alert)) {
        ++mixed_scenario_summary_alerts;
      } else {
        ++mixed_scenario_primary_alerts;
      }
    } else {
      ++mixed_noise_fp;
      if (IsCooldownSummaryAlert(alert)) {
        ++mixed_noise_summary_fp;
      } else {
        ++mixed_noise_primary_fp;
      }
    }
  }
  const double mixed_noise_fpr =
      static_cast<double>(mixed_noise_fp) /
      static_cast<double>(kNoiseEventCount);
  EXPECT_EQ(mixed_detected, specs.size());
  EXPECT_LT(mixed_noise_fpr, 0.001);
  // Exactly one primary alert per scenario, plus the expected cooldown summary
  // from the cancel-ratio scenario's repeated flash-cancel alerts.
  EXPECT_EQ(mixed_scenario_primary_alerts, specs.size());
  EXPECT_EQ(mixed_scenario_summary_alerts, 1u);
  EXPECT_EQ(mixed_alerts.size(),
            specs.size() + 1u + mixed_noise_primary_fp + mixed_noise_summary_fp);

  const double detection_rate =
      static_cast<double>(mixed_detected) / static_cast<double>(specs.size());
  const double isolated_detection_rate =
      static_cast<double>(isolated_detected) /
      static_cast<double>(specs.size());
  EXPECT_DOUBLE_EQ(detection_rate, 1.0);
  EXPECT_DOUBLE_EQ(isolated_detection_rate, 1.0);

  RecordProperty("detection_rate", FormatFixed(detection_rate, 6));
  RecordProperty("isolated_detection_rate",
                 FormatFixed(isolated_detection_rate, 6));
  RecordProperty("scenarios_detected", std::to_string(mixed_detected));
  RecordProperty("noise_events", std::to_string(noise_events.size()));
  RecordProperty("noise_false_positives", std::to_string(noise_alerts.size()));
  RecordProperty("noise_summary_false_positives",
                 std::to_string(noise_summary_alerts));
  RecordProperty("false_positive_rate", FormatFixed(noise_fpr, 9));
  RecordProperty("mixed_noise_false_positives",
                 std::to_string(mixed_noise_fp));
  RecordProperty("mixed_noise_primary_false_positives",
                 std::to_string(mixed_noise_primary_fp));
  RecordProperty("mixed_noise_summary_false_positives",
                 std::to_string(mixed_noise_summary_fp));
  RecordProperty("mixed_scenario_summary_alerts",
                 std::to_string(mixed_scenario_summary_alerts));
  RecordProperty("isolated_scenarios_detected",
                 std::to_string(isolated_detected));
  RecordProperty("noise_orders_ge_500", std::to_string(diag.orders_ge_500));
  RecordProperty("noise_orders_ge_1000", std::to_string(diag.orders_ge_1000));
  RecordProperty("noise_bulk_cancels_ge_500",
                 std::to_string(diag.bulk_cancels_ge_500));
  RecordProperty("noise_bulk_cancels_ge_1000",
                 std::to_string(diag.bulk_cancels_ge_1000));
  RecordProperty("noise_auction_events", std::to_string(diag.auction_events));
  RecordProperty("noise_auction_orders_ge_1000",
                 std::to_string(diag.auction_orders_ge_1000));
  RecordProperty("noise_auction_cancels_ge_1000",
                 std::to_string(diag.auction_cancels_ge_1000));
  RecordProperty("noise_auction_ref_updates",
                 std::to_string(diag.auction_ref_updates));
  RecordProperty("noise_trade_count", std::to_string(diag.trade_count));
  RecordProperty("noise_self_trades", std::to_string(diag.self_trades));
  RecordProperty("noise_bidirectional_pair_count",
                 std::to_string(diag.bidirectional_pair_count));
  RecordProperty("noise_max_orders_per_10s",
                 std::to_string(diag.max_orders_per_10s));
  RecordProperty("noise_max_cancel_ratio_10s",
                 FormatFixed(diag.max_cancel_ratio_10s, 6));
  RecordProperty("noise_max_mid_swing_bps",
                 FormatFixed(diag.max_mid_swing_bps, 3));

  std::ostringstream summary;
  summary << std::fixed << "[F4.1] detection_rate="
          << std::setprecision(6) << detection_rate
          << " isolated_detection_rate=" << isolated_detection_rate
          << " scenarios_detected=" << mixed_detected << "/" << specs.size()
          << " isolated_scenarios_detected=" << isolated_detected << "/"
          << specs.size() << " noise_events=" << noise_events.size()
          << " noise_false_positives=" << noise_alerts.size()
          << " noise_summary_false_positives=" << noise_summary_alerts
          << " false_positive_rate=" << std::setprecision(9) << noise_fpr
          << " mixed_noise_false_positives=" << mixed_noise_fp
          << " mixed_noise_primary_false_positives=" << mixed_noise_primary_fp
          << " mixed_noise_summary_false_positives=" << mixed_noise_summary_fp
          << " mixed_false_positive_rate=" << mixed_noise_fpr
          << " mixed_scenario_primary_alerts=" << mixed_scenario_primary_alerts
          << " mixed_scenario_summary_alerts=" << mixed_scenario_summary_alerts
          << " total_mixed_alerts=" << mixed_alerts.size();
  std::cout << summary.str() << std::endl;

  std::ostringstream gates;
  gates << std::fixed << "[F4.1-noise-gates] orders_ge_500="
        << diag.orders_ge_500 << " orders_ge_1000=" << diag.orders_ge_1000
        << " bulk_cancels_ge_500=" << diag.bulk_cancels_ge_500
        << " bulk_cancels_ge_1000=" << diag.bulk_cancels_ge_1000
        << " auction_events=" << diag.auction_events
        << " auction_orders_ge_1000=" << diag.auction_orders_ge_1000
        << " auction_cancels_ge_1000=" << diag.auction_cancels_ge_1000
        << " auction_ref_updates=" << diag.auction_ref_updates
        << " trades=" << diag.trade_count
        << " self_trades=" << diag.self_trades
        << " bidirectional_pairs=" << diag.bidirectional_pair_count
        << " max_orders_per_10s=" << diag.max_orders_per_10s
        << " max_cancel_ratio_10s=" << std::setprecision(6)
        << diag.max_cancel_ratio_10s
        << " max_mid_swing_bps=" << std::setprecision(3)
        << diag.max_mid_swing_bps;
  std::cout << gates.str() << std::endl;
}

TEST(ScenarioAccuracyTest, RealtimeAndOfflineEquivalenceAcrossAllScenarios) {
  const std::vector<ScenarioSpec> specs = BuildAllScenarios();
  std::vector<SurveillanceEvent> events;
  std::size_t total = 0;
  for (const ScenarioSpec& spec : specs) {
    total += spec.events.size();
  }
  events.reserve(total);
  for (const ScenarioSpec& spec : specs) {
    events.insert(events.end(), spec.events.begin(), spec.events.end());
  }
  NormalizeStream(events);

  RecordingSink live_sink;
  {
    SurveillancePipeline live(&live_sink, SurveillanceConfigSnapshot{},
                              AlertDispatcherConfig{});
    for (const SurveillanceEvent& event : events) {
      live.ProcessEvent(event);
    }
    live.Flush();
  }

  RecordingSink offline_sink;
  std::uint64_t processed = 0;
  {
    SurveillancePipeline offline(&offline_sink, SurveillanceConfigSnapshot{},
                                 AlertDispatcherConfig{});
    VectorEventSource source(events);
    processed = offline.RunSource(source);
    offline.Flush();
  }

  ASSERT_EQ(processed, events.size());
  // Each scenario emits its expected alert; Flush() additionally emits the
  // AlertDispatcher cooldown summary for the repeated flash-cancel alerts.
  ASSERT_GE(live_sink.alerts.size(), specs.size());
  ASSERT_EQ(offline_sink.alerts.size(), live_sink.alerts.size());
  for (std::size_t i = 0; i < live_sink.alerts.size(); ++i) {
    const AlertEvent& live_alert = live_sink.alerts[i];
    const AlertEvent& offline_alert = offline_sink.alerts[i];
    EXPECT_EQ(live_alert.alert_id, offline_alert.alert_id);
    EXPECT_EQ(live_alert.ts_ns, offline_alert.ts_ns);
    EXPECT_EQ(live_alert.rule, offline_alert.rule);
    EXPECT_EQ(live_alert.severity, offline_alert.severity);
    EXPECT_EQ(live_alert.account_id, offline_alert.account_id);
    EXPECT_EQ(live_alert.counterparty_id, offline_alert.counterparty_id);
    EXPECT_EQ(live_alert.symbol_id, offline_alert.symbol_id);
    EXPECT_EQ(live_alert.evidence_seq_start,
              offline_alert.evidence_seq_start);
    EXPECT_EQ(live_alert.evidence_seq_end, offline_alert.evidence_seq_end);
    EXPECT_EQ(live_alert.suppressed_count, offline_alert.suppressed_count);
    EXPECT_DOUBLE_EQ(live_alert.score, offline_alert.score);
    EXPECT_EQ(std::string(live_alert.summary),
              std::string(offline_alert.summary));
  }
  for (const ScenarioSpec& spec : specs) {
    EXPECT_TRUE(
        HasAlertFor(live_sink.alerts, spec.expected_rule, spec.accounts))
        << spec.name;
  }
}

}  // namespace
