#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <numeric>
#include <span>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <vector>

#include "margin/param_store.h"

namespace {

using margin::AccountId;
using margin::Amount;
using margin::AssetClass;
using margin::Bps;
using margin::InstrumentSpec;
using margin::kClearingScale;
using margin::MarginParamSnapshot;
using margin::MarginParamStore;
using margin::ParamUpdateStatus;
using margin::RiskTier;
using margin::RiskTierStatus;
using margin::RiskTierTable;
using margin::RiskTierValidationResult;
using margin::SettlementCycleType;
using margin::SymbolId;
using margin::SymbolMarginParams;

constexpr SymbolId kSym = 1;
constexpr SymbolId kOtherSym = 2;

RiskTierTable MakeTierTable(Bps maint_margin_bps, Bps close_fee_bps) {
  RiskTierTable table;
  const RiskTier tier{1'000'000'000'000LL, 10, maint_margin_bps, close_fee_bps,
                      0};
  const RiskTierValidationResult result = table.Load({tier});
  EXPECT_EQ(result.status, RiskTierStatus::kOk);
  return table;
}

SymbolMarginParams MakeParams(SymbolId symbol_id, std::uint64_t version) {
  InstrumentSpec spec;
  spec.symbol_id = symbol_id;
  spec.asset_class = AssetClass::kPerpetual;
  spec.settlement_cycle = SettlementCycleType::kTPlusZero;
  spec.contract_multiplier =
      kClearingScale + static_cast<Amount>(version);
  spec.qty_step = 1;
  spec.price_tick = 1;
  spec.maker_fee_bps = static_cast<Bps>(version % 5000);
  spec.taker_fee_bps = static_cast<Bps>((version * 7) % 5000);
  spec.is_linear = true;

  const Bps close_fee = static_cast<Bps>(version % 100);
  const Bps maint_margin = static_cast<Bps>(100 + version % 200);

  SymbolMarginParams params;
  params.spec = spec;
  params.risk_tiers = MakeTierTable(maint_margin, close_fee);
  params.close_fee_bps = close_fee;
  return params;
}

MarginParamSnapshot MakeSnapshot(std::uint64_t version) {
  MarginParamSnapshot snapshot;
  snapshot.version = version;
  snapshot.symbols.emplace(kSym, MakeParams(kSym, version));
  return snapshot;
}

bool IsConsistent(const MarginParamSnapshot& snapshot,
                  SymbolId symbol_id) noexcept {
  const SymbolMarginParams* params = snapshot.Find(symbol_id);
  if (params == nullptr) {
    return false;
  }
  const std::uint64_t version = snapshot.version;
  const Bps expected_close_fee = static_cast<Bps>(version % 100);
  const Bps expected_maint_margin =
      static_cast<Bps>(100 + version % 200);
  if (params->spec.symbol_id != symbol_id) {
    return false;
  }
  if (params->spec.contract_multiplier !=
      kClearingScale + static_cast<Amount>(version)) {
    return false;
  }
  if (params->spec.maker_fee_bps !=
      static_cast<Bps>(version % 5000)) {
    return false;
  }
  if (params->spec.taker_fee_bps !=
      static_cast<Bps>((version * 7) % 5000)) {
    return false;
  }
  if (params->close_fee_bps != expected_close_fee) {
    return false;
  }
  if (params->risk_tiers.size() != 1) {
    return false;
  }
  const RiskTier& tier = params->risk_tiers.tiers()[0];
  if (tier.maint_margin_bps != expected_maint_margin ||
      tier.close_fee_bps != expected_close_fee) {
    return false;
  }
  return true;
}

struct AccountEntry {
  AccountId account_id{0};
  std::int64_t qty{0};
};

TEST(ParamStoreTest, DefaultEmptySnapshotIsValid) {
  MarginParamStore store;
  const MarginParamSnapshot snapshot = store.SnapshotCopy();
  EXPECT_EQ(snapshot.version, 0U);
  EXPECT_TRUE(snapshot.IsValid());
  EXPECT_TRUE(snapshot.symbols.empty());
  EXPECT_EQ(snapshot.Find(kSym), nullptr);
  EXPECT_EQ(store.CurrentVersion(), 0U);

  {
    const auto guard = store.AcquireRead();
    EXPECT_EQ(guard->version, 0U);
    EXPECT_TRUE(guard->IsValid());
  }
}

TEST(ParamStoreTest, TryUpdateRejectsInvalidSnapshots) {
  MarginParamStore store(MakeSnapshot(3));

  auto expect_rejected = [&](const MarginParamSnapshot& invalid) {
    EXPECT_EQ(store.TryUpdate(invalid), ParamUpdateStatus::kInvalidSnapshot);
    const MarginParamSnapshot active = store.SnapshotCopy();
    EXPECT_EQ(active.version, 3U);
    EXPECT_TRUE(IsConsistent(active, kSym));
  };

  // Invalid InstrumentSpec (zero contract multiplier).
  {
    MarginParamSnapshot next = MakeSnapshot(99);
    next.symbols.at(kSym).spec.contract_multiplier = 0;
    expect_rejected(next);
  }

  // Invalid RiskTierTable (empty table).
  {
    MarginParamSnapshot next = MakeSnapshot(99);
    next.symbols.at(kSym).risk_tiers = RiskTierTable{};
    expect_rejected(next);
  }

  // Invalid RiskTierTable (invalid tier rejected by Load leaves table empty).
  {
    MarginParamSnapshot next = MakeSnapshot(99);
    SymbolMarginParams params = MakeParams(kSym, 50);
    RiskTierTable invalid_table;
    const RiskTier bad_tier{1'000'000'000'000LL, 10, 0, 0, 0};
    EXPECT_NE(invalid_table.Load({bad_tier}).status, RiskTierStatus::kOk);
    params.risk_tiers = invalid_table;
    next.symbols.clear();
    next.symbols.emplace(kSym, std::move(params));
    expect_rejected(next);
  }

  // Map key does not match spec.symbol_id.
  {
    MarginParamSnapshot next = MakeSnapshot(99);
    next.symbols.clear();
    next.symbols.emplace(kOtherSym, MakeParams(kSym, 99));
    expect_rejected(next);
  }

  // Negative close_fee_bps.
  {
    MarginParamSnapshot next = MakeSnapshot(99);
    next.symbols.at(kSym).close_fee_bps = -1;
    expect_rejected(next);
  }

  // close_fee_bps at or above kBpsScale.
  {
    MarginParamSnapshot next = MakeSnapshot(99);
    next.symbols.at(kSym).close_fee_bps = margin::kBpsScale;
    expect_rejected(next);
  }

  // A valid update still succeeds and replaces the active snapshot.
  EXPECT_EQ(store.TryUpdate(MakeSnapshot(4)), ParamUpdateStatus::kOk);
  EXPECT_EQ(store.CurrentVersion(), 4U);
}

TEST(ParamStoreTest, ConstructorRejectsInvalidSnapshot) {
  MarginParamSnapshot invalid = MakeSnapshot(5);
  invalid.symbols.at(kSym).spec.contract_multiplier = 0;
  EXPECT_THROW(MarginParamStore store(std::move(invalid)),
               std::invalid_argument);

  MarginParamSnapshot mismatch = MakeSnapshot(5);
  mismatch.symbols.at(kSym).close_fee_bps = 7;
  EXPECT_THROW(MarginParamStore store(std::move(mismatch)),
               std::invalid_argument);
}

TEST(ParamStoreTest, TryUpdateRejectsMismatchedTierCloseFee) {
  MarginParamStore store(MakeSnapshot(3));
  MarginParamSnapshot next = MakeSnapshot(9);
  next.symbols.at(kSym).close_fee_bps =
      static_cast<Bps>(next.symbols.at(kSym).close_fee_bps + 1);
  EXPECT_EQ(store.TryUpdate(next), ParamUpdateStatus::kInvalidSnapshot);
  const MarginParamSnapshot active = store.SnapshotCopy();
  EXPECT_EQ(active.version, 3U);
  EXPECT_TRUE(IsConsistent(active, kSym));
}

TEST(ParamStoreTest, AtomicCrossFieldConsistency) {
  MarginParamStore store(MakeSnapshot(0));
  for (std::uint64_t version = 1; version <= 200; ++version) {
    const MarginParamSnapshot next = MakeSnapshot(version);
    EXPECT_EQ(store.TryUpdate(next), ParamUpdateStatus::kOk);

    const MarginParamSnapshot active = store.SnapshotCopy();
    EXPECT_EQ(active.version, version);
    EXPECT_TRUE(IsConsistent(active, kSym));
  }
}

TEST(ParamStoreTest, ForEachInBatchesEmptyExactNonExactAndZeroBatch) {
  MarginParamStore store(MakeSnapshot(7));

  int empty_calls = 0;
  const std::span<const int> empty_span;
  store.ForEachInBatches(empty_span,
                         [&](int, const MarginParamSnapshot&) {
                           ++empty_calls;
                         },
                         4);
  EXPECT_EQ(empty_calls, 0);

  // Exact multiple of batch size.
  std::vector<int> exact(10);
  std::iota(exact.begin(), exact.end(), 0);
  std::vector<int> exact_seen;
  store.ForEachInBatches(
      std::span<const int>(exact),
      [&](int item, const MarginParamSnapshot& snapshot) {
        EXPECT_EQ(snapshot.version, 7U);
        EXPECT_TRUE(IsConsistent(snapshot, kSym));
        exact_seen.push_back(item);
      },
      5);
  EXPECT_EQ(exact_seen, exact);

  // Non-exact multiple of batch size.
  std::vector<int> non_exact(13);
  std::iota(non_exact.begin(), non_exact.end(), 0);
  std::vector<int> non_exact_seen;
  store.ForEachInBatches(
      std::span<const int>(non_exact),
      [&](int item, const MarginParamSnapshot& snapshot) {
        EXPECT_EQ(snapshot.version, 7U);
        EXPECT_EQ(snapshot.Find(kSym)->spec.contract_multiplier,
                  kClearingScale + 7);
        non_exact_seen.push_back(item);
      },
      5);
  EXPECT_EQ(non_exact_seen, non_exact);

  // batch_size == 0 falls back to the default batch size.
  std::vector<int> zero_batch_seen;
  store.ForEachInBatches(
      std::span<const int>(non_exact),
      [&](int item, const MarginParamSnapshot& snapshot) {
        EXPECT_TRUE(IsConsistent(snapshot, kSym));
        zero_batch_seen.push_back(item);
      },
      0);
  EXPECT_EQ(zero_batch_seen, non_exact);
}

TEST(ParamStoreTest,
     ForEachInBatchesAllowsVersionAdvanceBetweenBatches) {
  MarginParamStore store(MakeSnapshot(0));
  std::vector<int> items(32);
  std::iota(items.begin(), items.end(), 0);

  std::atomic<bool> stop{false};
  std::atomic<bool> writer_failed{false};
  std::atomic<std::uint64_t> next_version{1};

  std::thread writer([&] {
    while (!stop.load(std::memory_order_acquire)) {
      const std::uint64_t version =
          next_version.fetch_add(1, std::memory_order_relaxed);
      if (store.TryUpdate(MakeSnapshot(version)) !=
          ParamUpdateStatus::kOk) {
        writer_failed.store(true, std::memory_order_release);
        break;
      }
      std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
  });

  std::uint64_t last_version = 0;
  std::uint64_t distinct_versions = 0;
  bool reader_failed = false;
  store.ForEachInBatches(
      std::span<const int>(items),
      [&](int, const MarginParamSnapshot& snapshot) {
        if (!IsConsistent(snapshot, kSym) ||
            snapshot.version < last_version) {
          reader_failed = true;
        }
        if (snapshot.version != last_version) {
          ++distinct_versions;
        }
        last_version = snapshot.version;
        std::this_thread::sleep_for(std::chrono::microseconds(300));
      },
      4);

  stop.store(true, std::memory_order_release);
  writer.join();

  EXPECT_FALSE(writer_failed.load(std::memory_order_acquire));
  EXPECT_FALSE(reader_failed);
  EXPECT_GE(distinct_versions, 2U);
}

TEST(ParamStoreTest, ConcurrentHotReloadStressTest) {
  constexpr std::size_t kAccountCount = 100'000;
  constexpr std::uint64_t kUpdateCount = 10'000;
  constexpr std::size_t kBatchSize = 256;
  constexpr std::size_t kReaderCount = 2;

  std::vector<AccountEntry> entries(kAccountCount);
  for (std::size_t i = 0; i < entries.size(); ++i) {
    entries[i].account_id = static_cast<AccountId>(i + 1);
    entries[i].qty = static_cast<std::int64_t>((i % 21) - 10);
  }

  MarginParamStore store(MakeSnapshot(0));

  std::atomic<bool> done{false};
  std::atomic<bool> reader_failed{false};
  std::atomic<std::size_t> readers_ready{0};
  std::atomic<std::uint64_t> items_read{0};
  std::atomic<std::uint64_t> version_transitions{0};

  auto reader = [&] {
    readers_ready.fetch_add(1, std::memory_order_release);
    bool failed = false;
    std::uint64_t last_version = 0;
    std::uint64_t local_items = 0;
    std::uint64_t local_transitions = 0;
    while (!done.load(std::memory_order_acquire) && !failed) {
      store.ForEachInBatches(
          std::span<const AccountEntry>(entries),
          [&](const AccountEntry&, const MarginParamSnapshot& snapshot) {
            if (failed) {
              return;
            }
            if (!IsConsistent(snapshot, kSym) ||
                snapshot.version < last_version) {
              failed = true;
              return;
            }
            ++local_items;
            if (snapshot.version != last_version) {
              ++local_transitions;
            }
            last_version = snapshot.version;
          },
          kBatchSize);
    }
    items_read.fetch_add(local_items, std::memory_order_relaxed);
    version_transitions.fetch_add(local_transitions,
                                  std::memory_order_relaxed);
    if (failed) {
      reader_failed.store(true, std::memory_order_release);
    }
  };

  std::vector<std::thread> readers;
  readers.reserve(kReaderCount);
  for (std::size_t i = 0; i < kReaderCount; ++i) {
    readers.emplace_back(reader);
  }
  while (readers_ready.load(std::memory_order_acquire) < kReaderCount) {
    std::this_thread::yield();
  }

  bool writer_ok = true;
  const auto start = std::chrono::steady_clock::now();
  for (std::uint64_t version = 1; version <= kUpdateCount; ++version) {
    if (store.TryUpdate(MakeSnapshot(version)) != ParamUpdateStatus::kOk) {
      writer_ok = false;
      break;
    }
  }
  const auto elapsed = std::chrono::steady_clock::now() - start;

  done.store(true, std::memory_order_release);
  for (std::thread& thread : readers) {
    thread.join();
  }

  EXPECT_TRUE(writer_ok);
  EXPECT_FALSE(reader_failed.load(std::memory_order_acquire));
  EXPECT_GT(items_read.load(std::memory_order_acquire), 0U);
  EXPECT_GT(version_transitions.load(std::memory_order_acquire), 1U);
  EXPECT_EQ(store.CurrentVersion(), kUpdateCount);
  EXPECT_TRUE(IsConsistent(store.SnapshotCopy(), kSym));
  EXPECT_LT(std::chrono::duration_cast<std::chrono::seconds>(elapsed).count(),
            30)
      << "Writer hot-reload was starved by reader locks";
}

TEST(ParamStoreTest, AtomicMultiSymbolSnapshotSwap) {
  constexpr SymbolId kThirdSym = 3;
  constexpr std::uint64_t kMaxVersion = 3'000;
  constexpr std::size_t kReaderCount = 2;

  // Version v always contains kSym; kOtherSym iff v is even; kThirdSym iff
  // v % 3 == 0. Each present symbol carries fields derived from v.
  auto make_snapshot = [&](std::uint64_t version) {
    MarginParamSnapshot snapshot;
    snapshot.version = version;
    snapshot.symbols.emplace(kSym, MakeParams(kSym, version));
    if (version % 2 == 0) {
      snapshot.symbols.emplace(kOtherSym, MakeParams(kOtherSym, version));
    }
    if (version % 3 == 0) {
      snapshot.symbols.emplace(kThirdSym, MakeParams(kThirdSym, version));
    }
    return snapshot;
  };

  MarginParamStore store(make_snapshot(0));

  std::atomic<bool> done{false};
  std::atomic<bool> failed{false};
  std::atomic<std::uint64_t> observations{0};
  std::atomic<std::size_t> readers_ready{0};

  auto reader = [&] {
    bool first = true;
    while (!done.load(std::memory_order_acquire) &&
           !failed.load(std::memory_order_acquire)) {
      const auto guard = store.AcquireRead();
      const MarginParamSnapshot& snapshot = *guard;
      const std::uint64_t version = snapshot.version;
      const Bps expected_close_fee = static_cast<Bps>(version % 100);
      const Amount expected_multiplier =
          kClearingScale + static_cast<Amount>(version);

      bool ok = snapshot.IsValid() && snapshot.Find(kSym) != nullptr;
      for (const auto& [symbol_id, params] : snapshot.symbols) {
        if (params.spec.contract_multiplier != expected_multiplier ||
            params.close_fee_bps != expected_close_fee) {
          ok = false;
        }
        if (symbol_id == kOtherSym && version % 2 != 0) {
          ok = false;
        }
        if (symbol_id == kThirdSym && version % 3 != 0) {
          ok = false;
        }
      }
      if (version % 2 == 0 && snapshot.Find(kOtherSym) == nullptr) {
        ok = false;
      }
      if (version % 3 == 0 && snapshot.Find(kThirdSym) == nullptr) {
        ok = false;
      }
      if (!ok) {
        failed.store(true, std::memory_order_release);
      }
      observations.fetch_add(1, std::memory_order_relaxed);
      if (first) {
        first = false;
        readers_ready.fetch_add(1, std::memory_order_release);
      }
    }
  };

  std::vector<std::thread> readers;
  readers.reserve(kReaderCount);
  for (std::size_t i = 0; i < kReaderCount; ++i) {
    readers.emplace_back(reader);
  }
  while (readers_ready.load(std::memory_order_acquire) < kReaderCount) {
    std::this_thread::yield();
  }

  bool writer_ok = true;
  for (std::uint64_t version = 1; version <= kMaxVersion; ++version) {
    if (store.TryUpdate(make_snapshot(version)) != ParamUpdateStatus::kOk) {
      writer_ok = false;
      break;
    }
  }

  done.store(true, std::memory_order_release);
  for (std::thread& thread : readers) {
    thread.join();
  }

  EXPECT_TRUE(writer_ok);
  EXPECT_FALSE(failed.load(std::memory_order_acquire));
  EXPECT_GT(observations.load(std::memory_order_acquire), 0U);
  EXPECT_EQ(store.CurrentVersion(), kMaxVersion);
}

}  // namespace
