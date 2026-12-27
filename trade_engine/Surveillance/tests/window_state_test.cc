#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <iostream>
#include <limits>
#include <random>
#include <string>

#include "surveillance/event_time_window.h"
#include "surveillance/window_state.h"

namespace {

using surveillance::AccountPairKey;
using surveillance::AccountPairKeyHash;
using surveillance::AccountPairWindowState;
using surveillance::AccountWindowState;
using surveillance::BoundedLruMap;
using surveillance::EventTimeWindow;
using surveillance::MakeAccountPairKey;
using surveillance::OrderSubmitInfo;
using surveillance::WindowStateIndex;
using surveillance::WindowStateLimits;

TEST(EventTimeWindowTest, MonotonicNanosecondPrecision) {
  EventTimeWindow window(1'000'000'000ULL);  // 1 second in ns
  window.Push(1000, 5);
  window.Push(1001, 7);  // 1 ns later is preserved distinctly
  EXPECT_EQ(window.Count(), 2u);
  EXPECT_EQ(window.Sum(), 12u);
  EXPECT_EQ(window.window_ns(), 1'000'000'000ULL);
  EXPECT_EQ(window.latest_ts_ns(), 1001u);
  ASSERT_TRUE(window.OldestTs().has_value());
  EXPECT_EQ(*window.OldestTs(), 1000u);

  // Exactly at the window boundary is still retained.
  window.EvictExpired(1'000'000'000ULL + 1000);
  EXPECT_EQ(window.Count(), 2u);

  // 1 ns past the boundary expires the oldest entry only.
  window.EvictExpired(1'000'000'000ULL + 1001);
  EXPECT_EQ(window.Count(), 1u);
  EXPECT_EQ(window.Sum(), 7u);
  ASSERT_TRUE(window.OldestTs().has_value());
  EXPECT_EQ(*window.OldestTs(), 1001u);
}

TEST(EventTimeWindowTest, OverflowSafeEvictionNearUint64Max) {
  constexpr std::uint64_t kMax = std::numeric_limits<std::uint64_t>::max();
  EventTimeWindow window(100);
  window.Push(kMax - 200, 10);
  window.Push(kMax - 150, 20);
  EXPECT_EQ(window.Count(), 2u);
  EXPECT_EQ(window.Sum(), 30u);

  window.Push(kMax, 30);
  EXPECT_EQ(window.latest_ts_ns(), kMax);
  EXPECT_EQ(window.Count(), 1u);
  EXPECT_EQ(window.Sum(), 30u);
}

TEST(EventTimeWindowTest, OutOfOrderExpiredEventIgnoredAndInWindowKeptSorted) {
  EventTimeWindow window(100);
  window.Push(1000, 1);
  window.Push(1050, 2);  // latest = 1050

  // 1050 - 900 = 150 > 100: already expired, ignored.
  window.Push(900, 4);
  EXPECT_EQ(window.Count(), 2u);
  EXPECT_EQ(window.Sum(), 3u);

  // In-window late event is kept and inserted in timestamp order.
  window.Push(1020, 8);
  EXPECT_EQ(window.Count(), 3u);
  EXPECT_EQ(window.Sum(), 11u);

  // Evicting from the front must remove 1000 then 1020, keeping 1050.
  window.EvictExpired(1140);
  EXPECT_EQ(window.Count(), 1u);
  EXPECT_EQ(window.Sum(), 2u);
  ASSERT_TRUE(window.OldestTs().has_value());
  EXPECT_EQ(*window.OldestTs(), 1050u);
}

TEST(EventTimeWindowTest, MaxEntriesDropsOldest) {
  EventTimeWindow window(1'000, /*max_entries=*/3);
  window.Push(10, 1);
  window.Push(20, 2);
  window.Push(30, 3);
  window.Push(40, 4);
  EXPECT_EQ(window.Count(), 3u);
  EXPECT_EQ(window.Sum(), 9u);  // 2 + 3 + 4
  ASSERT_TRUE(window.OldestTs().has_value());
  EXPECT_EQ(*window.OldestTs(), 20u);
}

TEST(EventTimeWindowTest, ClearResetsAllState) {
  EventTimeWindow window(100, 2);
  window.Push(1000, 5);
  window.Push(1010, 7);
  window.Push(1020, 9);  // cap 2 drops value 5
  ASSERT_EQ(window.Count(), 2u);
  EXPECT_EQ(window.Sum(), 16u);

  window.Clear();
  EXPECT_TRUE(window.Empty());
  EXPECT_EQ(window.Count(), 0u);
  EXPECT_EQ(window.Sum(), 0u);
  EXPECT_EQ(window.latest_ts_ns(), 0u);
  EXPECT_FALSE(window.OldestTs().has_value());
  EXPECT_EQ(window.window_ns(), 100u);

  window.Push(50, 3);
  EXPECT_EQ(window.Count(), 1u);
  EXPECT_EQ(window.Sum(), 3u);
}

TEST(EventTimeWindowTest, SumSaturatesWithoutUnsignedOverflow) {
  constexpr std::uint64_t kMax = std::numeric_limits<std::uint64_t>::max();
  EventTimeWindow window(1000);
  window.Push(10, kMax);
  EXPECT_EQ(window.Sum(), kMax);
  window.Push(20, 5);
  EXPECT_EQ(window.Sum(), kMax);
  EXPECT_EQ(window.Count(), 2u);

  window.Clear();
  EXPECT_EQ(window.Sum(), 0u);
  window.Push(30, 1);
  EXPECT_EQ(window.Sum(), 1u);
}

TEST(EventTimeWindowTest, SpuriousSaturationPreventedOnCapReplacement) {
  constexpr std::uint64_t kMax = std::numeric_limits<std::uint64_t>::max();
  EventTimeWindow window(1000, /*max_entries=*/1);
  window.Push(10, kMax);
  EXPECT_EQ(window.Sum(), kMax);

  // Eviction happens before adding to the sum, so the new entry does not
  // observe a stale saturated total.
  window.Push(20, 1);
  EXPECT_EQ(window.Count(), 1u);
  EXPECT_EQ(window.Sum(), 1u);
  ASSERT_TRUE(window.OldestTs().has_value());
  EXPECT_EQ(*window.OldestTs(), 20u);
}

TEST(EventTimeWindowTest, EmptyWindowAfterSaturationResetsSum) {
  constexpr std::uint64_t kMax = std::numeric_limits<std::uint64_t>::max();
  EventTimeWindow window(100);
  window.Push(10, kMax);
  window.Push(20, 5);
  EXPECT_EQ(window.Sum(), kMax);

  window.EvictExpired(1000);
  EXPECT_TRUE(window.Empty());
  EXPECT_EQ(window.Count(), 0u);
  EXPECT_EQ(window.Sum(), 0u);

  window.Push(1000, 3);
  EXPECT_EQ(window.Count(), 1u);
  EXPECT_EQ(window.Sum(), 3u);
}

TEST(EventTimeWindowTest, LateOutOfOrderAtCapacityIgnored) {
  EventTimeWindow window(1'000, /*max_entries=*/3);
  window.Push(1000, 1);
  window.Push(1010, 2);
  window.Push(1020, 3);
  ASSERT_EQ(window.Count(), 3u);
  EXPECT_EQ(window.Sum(), 6u);

  // In-window but older than the retained oldest: ignored, live entries kept.
  window.Push(990, 100);
  EXPECT_EQ(window.Count(), 3u);
  EXPECT_EQ(window.Sum(), 6u);
  ASSERT_TRUE(window.OldestTs().has_value());
  EXPECT_EQ(*window.OldestTs(), 1000u);

  // In-window event newer than front still displaces the oldest entry.
  window.Push(1005, 4);
  EXPECT_EQ(window.Count(), 3u);
  EXPECT_EQ(window.Sum(), 9u);  // 2 + 3 + 4
  ASSERT_TRUE(window.OldestTs().has_value());
  EXPECT_EQ(*window.OldestTs(), 1005u);
}

TEST(EventTimeWindowTest, ZeroMaxEntriesIsUnlimited) {
  EventTimeWindow window(1'000'000);
  for (std::uint64_t i = 0; i < 300; ++i) {
    window.Push(i, 1);
  }
  EXPECT_EQ(window.Count(), 300u);
  EXPECT_EQ(window.Sum(), 300u);
}

TEST(BoundedLruMapTest, EvictsLeastRecentlyUsedAndFindRefreshesRecency) {
  BoundedLruMap<int, int> map(3);
  map.Insert(1, 10);
  map.Insert(2, 20);
  map.Insert(3, 30);

  // Access 1 so 2 becomes the least recently used entry.
  int* refreshed = map.Find(1);
  ASSERT_NE(refreshed, nullptr);
  EXPECT_EQ(*refreshed, 10);

  map.Insert(4, 40);
  EXPECT_EQ(map.size(), 3u);
  EXPECT_EQ(map.eviction_count(), 1u);
  EXPECT_EQ(map.Find(2), nullptr);
  EXPECT_NE(map.Find(1), nullptr);
  EXPECT_NE(map.Find(3), nullptr);
  EXPECT_NE(map.Find(4), nullptr);
}

TEST(BoundedLruMapTest, ZeroCapacityDisablesStorage) {
  BoundedLruMap<int, int> map(0);
  map.Insert(1, 10);
  EXPECT_EQ(map.size(), 0u);
  EXPECT_TRUE(map.empty());
  EXPECT_EQ(map.Find(1), nullptr);
  EXPECT_EQ(map.eviction_count(), 0u);

  int& ref = map.GetOrCreate(5);
  ref = 42;
  EXPECT_EQ(ref, 42);
  EXPECT_EQ(map.size(), 0u);
  EXPECT_EQ(map.Find(5), nullptr);
  EXPECT_EQ(map.eviction_count(), 0u);
}

TEST(BoundedLruMapTest, OverwriteExistingKeyDoesNotEvict) {
  BoundedLruMap<int, int> map(2);
  map.Insert(1, 10);
  map.Insert(2, 20);
  map.Insert(1, 11);  // overwrite refreshes 1, no eviction
  EXPECT_EQ(map.size(), 2u);
  EXPECT_EQ(map.eviction_count(), 0u);
  int* value = map.Find(1);
  ASSERT_NE(value, nullptr);
  EXPECT_EQ(*value, 11);

  map.Insert(3, 30);  // evicts 2 (now LRU)
  EXPECT_EQ(map.Find(2), nullptr);
  EXPECT_NE(map.Find(1), nullptr);
  EXPECT_NE(map.Find(3), nullptr);
  EXPECT_EQ(map.eviction_count(), 1u);
}

TEST(BoundedLruMapTest, EraseAndClear) {
  BoundedLruMap<int, int> map(2);
  map.Insert(1, 10);
  map.Insert(2, 20);
  EXPECT_TRUE(map.Erase(1));
  EXPECT_FALSE(map.Erase(1));
  EXPECT_EQ(map.size(), 1u);
  EXPECT_EQ(map.Find(1), nullptr);

  map.Insert(3, 30);
  map.Insert(4, 40);  // evicts 2
  EXPECT_EQ(map.eviction_count(), 1u);

  map.Clear();
  EXPECT_TRUE(map.empty());
  EXPECT_EQ(map.size(), 0u);
  EXPECT_EQ(map.eviction_count(), 0u);
  EXPECT_EQ(map.max_entries(), 2u);

  map.Insert(5, 50);
  EXPECT_NE(map.Find(5), nullptr);
  EXPECT_EQ(map.eviction_count(), 0u);
}

TEST(BoundedLruMapTest, GetOrCreateRefreshesRecencyAndConstructs) {
  BoundedLruMap<int, int> map(2);
  map.GetOrCreate(1) = 1;
  map.GetOrCreate(2) = 2;
  EXPECT_EQ(map.GetOrCreate(1), 1);
  map.GetOrCreate(3) = 3;  // evicts 2
  EXPECT_EQ(map.Find(2), nullptr);
  EXPECT_NE(map.Find(1), nullptr);
  EXPECT_EQ(map.eviction_count(), 1u);
}

TEST(BoundedLruMapTest, ConstFindDoesNotRefreshRecencyButTouchDoes) {
  BoundedLruMap<int, int> map(2);
  map.Insert(1, 10);
  map.Insert(2, 20);  // 1 is now LRU

  const BoundedLruMap<int, int>& const_map = map;
  ASSERT_NE(const_map.Find(1), nullptr);
  ASSERT_NE(const_map.Find(2), nullptr);
  // Const lookup must not refresh 1; inserting 3 evicts 1.
  map.Insert(3, 30);
  EXPECT_EQ(map.Find(1), nullptr);
  EXPECT_NE(map.Find(2), nullptr);
  EXPECT_NE(map.Find(3), nullptr);
  EXPECT_EQ(map.eviction_count(), 1u);

  // 2 is LRU now; Touch refreshes it so 3 becomes the next victim.
  EXPECT_TRUE(map.Touch(2));
  EXPECT_FALSE(map.Touch(99));
  map.Insert(4, 40);  // evicts 3
  EXPECT_EQ(map.Find(3), nullptr);
  EXPECT_NE(map.Find(2), nullptr);
  EXPECT_NE(map.Find(4), nullptr);
  EXPECT_EQ(map.eviction_count(), 2u);
}

TEST(AccountPairKeyTest, CanonicalizesOrderAndHashesEqually) {
  const AccountPairKey ab = MakeAccountPairKey(42, 7);
  const AccountPairKey ba = MakeAccountPairKey(7, 42);
  EXPECT_EQ(ab, ba);
  EXPECT_EQ(ab.first, 7u);
  EXPECT_EQ(ab.second, 42u);

  const AccountPairKeyHash hash{};
  EXPECT_EQ(hash(ab), hash(ba));

  const AccountPairKey same = MakeAccountPairKey(9, 9);
  EXPECT_EQ(same.first, 9u);
  EXPECT_EQ(same.second, 9u);
  EXPECT_EQ(hash(same), hash(MakeAccountPairKey(9, 9)));
  EXPECT_NE(hash(same), 0u);
  EXPECT_NE(hash(MakeAccountPairKey(0, 0)), 0u);
  EXPECT_NE(hash(MakeAccountPairKey(9, 9)),
            hash(MakeAccountPairKey(10, 10)));
}

TEST(WindowStateIndexTest, RecyclesEvictedWindowStateInPlace) {
  WindowStateLimits limits;
  limits.max_accounts = 1;
  limits.max_symbols = 1;
  limits.max_account_pairs = 1;
  limits.max_orders = 1;
  limits.window_ns = 1'000;
  limits.max_events_per_window = 4;
  WindowStateIndex index(limits);

  AccountWindowState& first = index.GetOrCreateAccount(1);
  first.order_events.Push(100, 7);
  first.order_events.Push(110, 3);
  first.net_position = 99;

  // Evicting account 1 recycles its state for account 2 after Reset().
  AccountWindowState& second = index.GetOrCreateAccount(2);
  EXPECT_EQ(second.order_events.Count(), 0u);
  EXPECT_EQ(second.order_events.Sum(), 0u);
  EXPECT_EQ(second.net_position, 0);
  EXPECT_EQ(second.order_events.window_ns(), 1'000u);
  EXPECT_EQ(index.FindAccount(1), nullptr);
  EXPECT_EQ(index.account_evictions(), 1u);
}

TEST(WindowStateIndexTest, TracksAccountsSymbolsPairsAndOrders) {
  WindowStateLimits limits;
  limits.max_accounts = 4;
  limits.max_symbols = 4;
  limits.max_account_pairs = 4;
  limits.max_orders = 4;
  limits.window_ns = 1'000;
  limits.max_events_per_window = 2;

  WindowStateIndex index(limits);

  AccountWindowState& account = index.GetOrCreateAccount(11);
  account.order_events.Push(100, 1);
  account.order_events.Push(200, 1);
  account.order_events.Push(300, 1);
  EXPECT_EQ(account.order_events.Count(), 2u);
  EXPECT_EQ(account.order_events.window_ns(), 1'000u);
  EXPECT_EQ(index.GetOrCreateAccount(11).order_events.Count(), 2u);
  EXPECT_NE(index.FindAccount(11), nullptr);
  EXPECT_EQ(index.FindAccount(999), nullptr);
  EXPECT_EQ(index.account_count(), 1u);

  index.GetOrCreateSymbol(3).trade_events.Push(100, 5);
  EXPECT_NE(index.FindSymbol(3), nullptr);
  EXPECT_EQ(index.FindSymbol(4), nullptr);
  EXPECT_EQ(index.symbol_count(), 1u);

  // {a, b} and {b, a} map to the same canonical pair state.
  index.GetOrCreateAccountPair(5, 9).a_to_b_qty = 7;
  AccountPairWindowState* reverse = index.FindAccountPair(9, 5);
  ASSERT_NE(reverse, nullptr);
  EXPECT_EQ(reverse->a_to_b_qty, 7u);
  EXPECT_EQ(index.FindAccountPair(5, 10), nullptr);
  index.GetOrCreateAccountPair(5, 10);
  EXPECT_EQ(index.account_pair_count(), 2u);

  OrderSubmitInfo info;
  info.submit_ts_ns = 12345;
  info.account_id = 11;
  info.symbol_id = 3;
  info.side = trading::Side::kSell;
  info.price = 10050;
  info.qty = 25;
  index.RecordOrderSubmit(77, info);
  EXPECT_EQ(index.order_count(), 1u);
  OrderSubmitInfo* found = index.FindOrder(77);
  ASSERT_NE(found, nullptr);
  EXPECT_EQ(found->submit_ts_ns, 12345u);
  EXPECT_EQ(found->account_id, 11u);
  EXPECT_EQ(found->symbol_id, 3u);
  EXPECT_EQ(found->side, trading::Side::kSell);
  EXPECT_EQ(found->price, 10050);
  EXPECT_EQ(found->qty, 25);
  EXPECT_TRUE(index.EraseOrder(77));
  EXPECT_FALSE(index.EraseOrder(77));
  EXPECT_EQ(index.order_count(), 0u);

  // ClearAll empties every table including eviction counters.
  index.GetOrCreateAccount(1);
  index.GetOrCreateAccount(2);
  index.GetOrCreateAccount(3);
  index.GetOrCreateAccount(4);
  index.GetOrCreateAccount(5);  // evicts one account
  EXPECT_GT(index.account_evictions(), 0u);
  index.ClearAll();
  EXPECT_EQ(index.account_count(), 0u);
  EXPECT_EQ(index.symbol_count(), 0u);
  EXPECT_EQ(index.account_pair_count(), 0u);
  EXPECT_EQ(index.order_count(), 0u);
  EXPECT_EQ(index.account_evictions(), 0u);
  EXPECT_EQ(index.symbol_evictions(), 0u);
  EXPECT_EQ(index.account_pair_evictions(), 0u);
  EXPECT_EQ(index.order_evictions(), 0u);
}

TEST(WindowStateIndexTest, OneMillionEventsRespectGlobalCaps) {
  WindowStateLimits limits;
  limits.max_accounts = 2048;
  limits.max_symbols = 64;
  limits.max_account_pairs = 4096;
  limits.max_orders = 8192;
  limits.window_ns = 60'000'000'000ULL;
  limits.max_events_per_window = 256;

  WindowStateIndex index(limits);

  constexpr std::uint64_t kEvents = 1'000'000;
  constexpr std::uint64_t kAccounts = 10'000;
  constexpr std::uint64_t kSymbols = 256;
  constexpr std::uint64_t kOrders = 50'000;

  std::mt19937_64 rng(42);
  std::uint64_t ts = 1'000'000'000ULL;

  std::size_t max_accounts_seen = 0;
  std::size_t max_symbols_seen = 0;
  std::size_t max_pairs_seen = 0;
  std::size_t max_orders_seen = 0;

  const std::clock_t start = std::clock();
  for (std::uint64_t i = 0; i < kEvents; ++i) {
    ts += 1 + (rng() % 100);
    const trading::AccountId a = rng() % kAccounts;
    const trading::AccountId b = rng() % kAccounts;
    const trading::SymbolId symbol =
        static_cast<trading::SymbolId>(rng() % kSymbols);
    const trading::OrderId order_id = rng() % kOrders;

    AccountWindowState& account = index.GetOrCreateAccount(a);
    switch (i & 3u) {
      case 0:
        account.order_events.Push(ts, 1);
        break;
      case 1:
        account.cancel_events.Push(ts, 1);
        break;
      case 2:
        account.trade_events.Push(ts, 10);
        account.net_position += 10;
        break;
      default:
        account.order_events.Push(ts, 1);
        account.cancel_events.Push(ts, 1);
        break;
    }

    auto& symbol_state = index.GetOrCreateSymbol(symbol);
    symbol_state.trade_events.Push(ts, 1);
    symbol_state.total_volume += 1;

    auto& pair_state = index.GetOrCreateAccountPair(a, b);
    pair_state.mutual_trades.Push(ts, 1);
    if (a < b) {
      pair_state.a_to_b_qty += 1;
    } else {
      pair_state.b_to_a_qty += 1;
    }

    OrderSubmitInfo info;
    info.submit_ts_ns = ts;
    info.account_id = a;
    info.symbol_id = symbol;
    info.side = (i & 1u) ? trading::Side::kSell : trading::Side::kBuy;
    info.price = static_cast<trading::Price>(1000 + (i % 100));
    info.qty = static_cast<trading::Qty>(1 + (i % 10));
    index.RecordOrderSubmit(order_id, info);

    max_accounts_seen = std::max(max_accounts_seen, index.account_count());
    max_symbols_seen = std::max(max_symbols_seen, index.symbol_count());
    max_pairs_seen = std::max(max_pairs_seen, index.account_pair_count());
    max_orders_seen = std::max(max_orders_seen, index.order_count());
  }
  const std::clock_t end = std::clock();

  const double elapsed_ms =
      1000.0 * static_cast<double>(end - start) /
      static_cast<double>(CLOCKS_PER_SEC);
  std::cout << "[ WindowStateIndex ] 1,000,000 events elapsed: " << elapsed_ms
            << " ms (CPU)\n";
  RecordProperty("elapsed_ms", static_cast<int>(elapsed_ms));
  RecordProperty("account_evictions", std::to_string(index.account_evictions()));
  RecordProperty("symbol_evictions", std::to_string(index.symbol_evictions()));
  RecordProperty("account_pair_evictions",
                 std::to_string(index.account_pair_evictions()));
  RecordProperty("order_evictions", std::to_string(index.order_evictions()));

  EXPECT_LE(max_accounts_seen, limits.max_accounts);
  EXPECT_LE(max_symbols_seen, limits.max_symbols);
  EXPECT_LE(max_pairs_seen, limits.max_account_pairs);
  EXPECT_LE(max_orders_seen, limits.max_orders);

  EXPECT_LE(index.account_count(), limits.max_accounts);
  EXPECT_LE(index.symbol_count(), limits.max_symbols);
  EXPECT_LE(index.account_pair_count(), limits.max_account_pairs);
  EXPECT_LE(index.order_count(), limits.max_orders);

  EXPECT_GT(index.account_evictions(), 0u);
  EXPECT_GT(index.symbol_evictions(), 0u);
  EXPECT_GT(index.account_pair_evictions(), 0u);
  EXPECT_GT(index.order_evictions(), 0u);

  EXPECT_LE(elapsed_ms, 60'000.0);
}

}  // namespace
