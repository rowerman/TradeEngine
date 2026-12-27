#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <limits>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "surveillance/config.h"
#include "surveillance/types.h"

namespace {

using surveillance::RuleKind;
using surveillance::SurveillanceConfigSnapshot;
using surveillance::SurveillanceConfigStore;
using surveillance::ValidateConfig;

void ExpectInvalid(const SurveillanceConfigSnapshot& snapshot) {
  std::string error;
  EXPECT_FALSE(ValidateConfig(snapshot, &error));
  EXPECT_FALSE(error.empty());
  EXPECT_FALSE(ValidateConfig(snapshot));
}

TEST(SurveillanceConfigTest, DefaultSnapshotIsValid) {
  const SurveillanceConfigSnapshot snapshot{};
  std::string error = "sentinel";
  EXPECT_TRUE(ValidateConfig(snapshot, &error));
  EXPECT_TRUE(error.empty());
  EXPECT_EQ(snapshot.version, 1u);

  EXPECT_TRUE(snapshot.enable_spoofing);
  EXPECT_TRUE(snapshot.enable_wash_trade);
  EXPECT_TRUE(snapshot.enable_layering);
  EXPECT_TRUE(snapshot.enable_momentum_ignition);
  EXPECT_TRUE(snapshot.enable_cancel_ratio);
  EXPECT_TRUE(snapshot.enable_auction);

  EXPECT_TRUE(snapshot.IsRuleEnabled(RuleKind::kSpoofing));
  EXPECT_TRUE(snapshot.IsRuleEnabled(RuleKind::kWashTrade));
  EXPECT_TRUE(snapshot.IsRuleEnabled(RuleKind::kLayering));
  EXPECT_TRUE(snapshot.IsRuleEnabled(RuleKind::kMomentumIgnition));
  EXPECT_TRUE(snapshot.IsRuleEnabled(RuleKind::kAbnormalCancelRatio));
  EXPECT_TRUE(snapshot.IsRuleEnabled(RuleKind::kAuctionManipulation));
  EXPECT_TRUE(snapshot.IsRuleEnabled(RuleKind::kSurveillanceGap));

  EXPECT_TRUE(snapshot.exempt_accounts.empty());
  EXPECT_TRUE(snapshot.exempt_symbols.empty());
  EXPECT_TRUE(snapshot.exempt_groups.empty());
}

TEST(SurveillanceConfigTest, ExemptionsAndDisableFlags) {
  SurveillanceConfigSnapshot snapshot{};
  snapshot.exempt_accounts.insert(42);
  snapshot.exempt_symbols.insert(7);
  snapshot.exempt_groups.insert(99);

  EXPECT_TRUE(snapshot.IsAccountExempt(42));
  EXPECT_FALSE(snapshot.IsAccountExempt(43));
  EXPECT_TRUE(snapshot.IsSymbolExempt(7));
  EXPECT_FALSE(snapshot.IsSymbolExempt(8));
  EXPECT_TRUE(snapshot.IsGroupExempt(99));
  EXPECT_FALSE(snapshot.IsGroupExempt(100));

  snapshot.enable_spoofing = false;
  snapshot.enable_wash_trade = false;
  snapshot.enable_layering = false;
  snapshot.enable_momentum_ignition = false;
  snapshot.enable_cancel_ratio = false;
  snapshot.enable_auction = false;

  EXPECT_FALSE(snapshot.IsRuleEnabled(RuleKind::kSpoofing));
  EXPECT_FALSE(snapshot.IsRuleEnabled(RuleKind::kWashTrade));
  EXPECT_FALSE(snapshot.IsRuleEnabled(RuleKind::kLayering));
  EXPECT_FALSE(snapshot.IsRuleEnabled(RuleKind::kMomentumIgnition));
  EXPECT_FALSE(snapshot.IsRuleEnabled(RuleKind::kAbnormalCancelRatio));
  EXPECT_FALSE(snapshot.IsRuleEnabled(RuleKind::kAuctionManipulation));
  // Compliance gap auditing can never be disabled.
  EXPECT_TRUE(snapshot.IsRuleEnabled(RuleKind::kSurveillanceGap));
}

TEST(SurveillanceConfigTest, RejectsInvalidDoubleThresholds) {
  const double bad_values[] = {
      std::numeric_limits<double>::quiet_NaN(),
      std::numeric_limits<double>::infinity(),
      -std::numeric_limits<double>::infinity(),
      -0.001,
  };
  for (const double bad : bad_values) {
    {
      SurveillanceConfigSnapshot s{};
      s.spoofing.large_order_qty_multiplier = bad;
      ExpectInvalid(s);
    }
    {
      SurveillanceConfigSnapshot s{};
      s.wash_trade.min_bidirectionality_ratio = bad;
      ExpectInvalid(s);
    }
    {
      SurveillanceConfigSnapshot s{};
      s.wash_trade.min_volume_share = bad;
      ExpectInvalid(s);
    }
    {
      SurveillanceConfigSnapshot s{};
      s.momentum_ignition.min_price_move_bps = bad;
      ExpectInvalid(s);
    }
    {
      SurveillanceConfigSnapshot s{};
      s.momentum_ignition.min_reversal_ratio = bad;
      ExpectInvalid(s);
    }
    {
      SurveillanceConfigSnapshot s{};
      s.cancel_ratio.max_cancel_ratio = bad;
      ExpectInvalid(s);
    }
    {
      SurveillanceConfigSnapshot s{};
      s.cancel_ratio.min_flash_cancel_ratio = bad;
      ExpectInvalid(s);
    }
    {
      SurveillanceConfigSnapshot s{};
      s.auction.min_ref_price_drop_bps = bad;
      ExpectInvalid(s);
    }
    {
      SurveillanceConfigSnapshot s{};
      s.auction.limit_price_band_bps = bad;
      ExpectInvalid(s);
    }
  }
}

TEST(SurveillanceConfigTest, RejectsNegativeQuantityThresholds) {
  {
    SurveillanceConfigSnapshot s{};
    s.spoofing.min_large_order_qty = -1;
    ExpectInvalid(s);
  }
  {
    SurveillanceConfigSnapshot s{};
    s.wash_trade.min_mutual_qty = -1;
    ExpectInvalid(s);
  }
  {
    SurveillanceConfigSnapshot s{};
    s.layering.min_layer_order_qty = -1;
    ExpectInvalid(s);
  }
  {
    SurveillanceConfigSnapshot s{};
    s.layering.min_total_layer_qty = -1;
    ExpectInvalid(s);
  }
  {
    SurveillanceConfigSnapshot s{};
    s.momentum_ignition.min_ignition_qty = -1;
    ExpectInvalid(s);
  }
  {
    SurveillanceConfigSnapshot s{};
    s.auction.min_inducing_order_qty = -1;
    ExpectInvalid(s);
  }
}

TEST(SurveillanceConfigTest, RejectsOutOfRangeRatios) {
  {
    SurveillanceConfigSnapshot s{};
    s.wash_trade.min_bidirectionality_ratio = 0.5001;
    ExpectInvalid(s);
  }
  {
    SurveillanceConfigSnapshot s{};
    s.wash_trade.min_volume_share = 1.0001;
    ExpectInvalid(s);
  }
  {
    SurveillanceConfigSnapshot s{};
    s.cancel_ratio.min_flash_cancel_ratio = 1.0001;
    ExpectInvalid(s);
  }

  // Inclusive upper bounds are valid.
  {
    SurveillanceConfigSnapshot s{};
    s.wash_trade.min_bidirectionality_ratio = 0.5;
    s.wash_trade.min_volume_share = 1.0;
    s.cancel_ratio.min_flash_cancel_ratio = 1.0;
    std::string error;
    EXPECT_TRUE(ValidateConfig(s, &error));
    EXPECT_TRUE(error.empty());
  }

  // Sanitize restores out-of-range ratios to safe defaults.
  const SurveillanceConfigSnapshot defaults{};
  SurveillanceConfigSnapshot bad{};
  bad.wash_trade.min_bidirectionality_ratio = 0.75;
  bad.wash_trade.min_volume_share = 2.0;
  bad.cancel_ratio.min_flash_cancel_ratio = 3.0;
  const auto clean = SurveillanceConfigStore::Sanitize(bad);
  std::string error;
  EXPECT_TRUE(ValidateConfig(clean, &error));
  EXPECT_TRUE(error.empty());
  EXPECT_DOUBLE_EQ(clean.wash_trade.min_bidirectionality_ratio,
                   defaults.wash_trade.min_bidirectionality_ratio);
  EXPECT_DOUBLE_EQ(clean.wash_trade.min_volume_share,
                   defaults.wash_trade.min_volume_share);
  EXPECT_DOUBLE_EQ(clean.cancel_ratio.min_flash_cancel_ratio,
                   defaults.cancel_ratio.min_flash_cancel_ratio);
}

TEST(SurveillanceConfigTest, SanitizeRestoresSafeDefaults) {
  const double nan = std::numeric_limits<double>::quiet_NaN();
  const double inf = std::numeric_limits<double>::infinity();

  SurveillanceConfigSnapshot bad{};
  bad.spoofing.large_order_qty_multiplier = nan;
  bad.spoofing.min_large_order_qty = -5;
  bad.wash_trade.min_mutual_qty = -100;
  bad.wash_trade.min_bidirectionality_ratio = inf;
  bad.wash_trade.min_volume_share = -1.0;
  bad.layering.min_layer_order_qty = -1;
  bad.layering.min_total_layer_qty = -2;
  bad.momentum_ignition.min_price_move_bps = nan;
  bad.momentum_ignition.min_ignition_qty = -3;
  bad.momentum_ignition.min_reversal_ratio = -0.5;
  bad.cancel_ratio.max_cancel_ratio = inf;
  bad.cancel_ratio.min_flash_cancel_ratio = nan;
  bad.auction.min_ref_price_drop_bps = -1.0;
  bad.auction.min_inducing_order_qty = -7;
  bad.auction.limit_price_band_bps = -inf;
  // Valid custom values must be preserved by sanitization.
  bad.spoofing.cancel_after_trade_window_ns = 123;
  bad.exempt_accounts.insert(11);

  EXPECT_FALSE(ValidateConfig(bad));

  SurveillanceConfigSnapshot clean;
  EXPECT_NO_THROW(clean = SurveillanceConfigStore::Sanitize(bad));
  std::string error;
  EXPECT_TRUE(ValidateConfig(clean, &error));
  EXPECT_TRUE(error.empty());

  const SurveillanceConfigSnapshot defaults{};
  EXPECT_DOUBLE_EQ(clean.spoofing.large_order_qty_multiplier,
                   defaults.spoofing.large_order_qty_multiplier);
  EXPECT_EQ(clean.spoofing.min_large_order_qty,
            defaults.spoofing.min_large_order_qty);
  EXPECT_EQ(clean.wash_trade.min_mutual_qty,
            defaults.wash_trade.min_mutual_qty);
  EXPECT_DOUBLE_EQ(clean.wash_trade.min_bidirectionality_ratio,
                   defaults.wash_trade.min_bidirectionality_ratio);
  EXPECT_DOUBLE_EQ(clean.wash_trade.min_volume_share,
                   defaults.wash_trade.min_volume_share);
  EXPECT_EQ(clean.layering.min_layer_order_qty,
            defaults.layering.min_layer_order_qty);
  EXPECT_EQ(clean.layering.min_total_layer_qty,
            defaults.layering.min_total_layer_qty);
  EXPECT_DOUBLE_EQ(clean.momentum_ignition.min_price_move_bps,
                   defaults.momentum_ignition.min_price_move_bps);
  EXPECT_EQ(clean.momentum_ignition.min_ignition_qty,
            defaults.momentum_ignition.min_ignition_qty);
  EXPECT_DOUBLE_EQ(clean.momentum_ignition.min_reversal_ratio,
                   defaults.momentum_ignition.min_reversal_ratio);
  EXPECT_DOUBLE_EQ(clean.cancel_ratio.max_cancel_ratio,
                   defaults.cancel_ratio.max_cancel_ratio);
  EXPECT_DOUBLE_EQ(clean.cancel_ratio.min_flash_cancel_ratio,
                   defaults.cancel_ratio.min_flash_cancel_ratio);
  EXPECT_DOUBLE_EQ(clean.auction.min_ref_price_drop_bps,
                   defaults.auction.min_ref_price_drop_bps);
  EXPECT_EQ(clean.auction.min_inducing_order_qty,
            defaults.auction.min_inducing_order_qty);
  EXPECT_DOUBLE_EQ(clean.auction.limit_price_band_bps,
                   defaults.auction.limit_price_band_bps);

  EXPECT_EQ(clean.spoofing.cancel_after_trade_window_ns, 123u);
  EXPECT_TRUE(clean.IsAccountExempt(11));
}

TEST(SurveillanceConfigStoreTest, SequentialUpdatesIncrementVersionMonotonically) {
  SurveillanceConfigStore store;
  EXPECT_EQ(store.version(), 1u);
  {
    const auto guard = store.Read();
    EXPECT_EQ(guard->version, 1u);
  }

  std::uint64_t previous = store.version();
  for (int i = 0; i < 5; ++i) {
    SurveillanceConfigSnapshot next{};
    next.version = 999;  // Store assigns the authoritative version.
    const std::uint64_t updated = store.Update(std::move(next));
    EXPECT_EQ(updated, previous + 1);
    EXPECT_TRUE(store.version() >= previous);
    EXPECT_EQ(store.version(), updated);
    EXPECT_GT(updated, previous);
    previous = updated;

    const auto guard = store.Read();
    EXPECT_EQ(guard->version, updated);
  }

  SurveillanceConfigSnapshot custom{};
  custom.version = 10;
  SurveillanceConfigStore custom_store(custom);
  EXPECT_EQ(custom_store.version(), 10u);
  EXPECT_EQ(custom_store.Update({}), 11u);

  SurveillanceConfigSnapshot zero_version{};
  zero_version.version = 0;
  SurveillanceConfigStore zero_store(zero_version);
  EXPECT_EQ(zero_store.version(), 1u);
  {
    const auto guard = zero_store.Read();
    EXPECT_EQ(guard->version, 1u);
  }
}

TEST(SurveillanceConfigStoreTest, UpdateSanitizesInvalidInput) {
  SurveillanceConfigStore store;
  const double nan = std::numeric_limits<double>::quiet_NaN();

  SurveillanceConfigSnapshot next{};
  next.spoofing.large_order_qty_multiplier = nan;
  next.cancel_ratio.max_cancel_ratio = -1.0;
  next.spoofing.min_large_order_qty = -42;
  const std::uint64_t version = store.Update(next);

  const auto guard = store.Read();
  EXPECT_EQ(guard->version, version);
  EXPECT_DOUBLE_EQ(guard->spoofing.large_order_qty_multiplier,
                   SurveillanceConfigSnapshot{}.spoofing.large_order_qty_multiplier);
  EXPECT_DOUBLE_EQ(guard->cancel_ratio.max_cancel_ratio,
                   SurveillanceConfigSnapshot{}.cancel_ratio.max_cancel_ratio);
  EXPECT_EQ(guard->spoofing.min_large_order_qty,
            SurveillanceConfigSnapshot{}.spoofing.min_large_order_qty);
  EXPECT_TRUE(ValidateConfig(*guard));
}

TEST(SurveillanceConfigStoreTest, ConcurrentReadersAndHotUpdates) {
  constexpr int kWriters = 2;
  constexpr int kUpdatesPerWriter = 5000;  // 10,000 total hot updates.
  constexpr int kReaders = 2;

  SurveillanceConfigStore store;
  std::atomic<bool> writers_done{false};
  std::atomic<bool> failed{false};
  std::vector<std::uint64_t> writer_versions[kWriters];

  auto writer = [&](int writer_index) {
    auto& versions = writer_versions[writer_index];
    versions.reserve(kUpdatesPerWriter);
    const auto marker = static_cast<std::uint64_t>(100'000 + writer_index);
    for (int i = 0; i < kUpdatesPerWriter; ++i) {
      SurveillanceConfigSnapshot next{};
      next.exempt_accounts.insert(marker);
      next.exempt_symbols.insert(static_cast<trading::SymbolId>(marker));
      next.spoofing.large_order_qty_multiplier =
          1.0 + static_cast<double>(i % 16);
      next.spoofing.min_large_order_qty = static_cast<trading::Qty>(i % 1000);
      next.cancel_ratio.max_cancel_ratio =
          0.5 + 0.01 * static_cast<double>(i % 40);
      next.wash_trade.min_bidirectionality_ratio =
          0.1 + 0.01 * static_cast<double>(i % 60);
      versions.push_back(store.Update(std::move(next)));
    }
  };

  auto validate_snapshot = [&](const SurveillanceConfigSnapshot& snapshot) {
    if (snapshot.version == 0 || !ValidateConfig(snapshot)) {
      return false;
    }
    if (snapshot.exempt_accounts.empty()) {
      return snapshot.exempt_symbols.empty();
    }
    if (snapshot.exempt_accounts.size() != 1 ||
        snapshot.exempt_symbols.size() != 1) {
      return false;
    }
    const auto account = *snapshot.exempt_accounts.begin();
    const auto symbol = *snapshot.exempt_symbols.begin();
    if (static_cast<std::uint64_t>(symbol) != account) {
      return false;
    }
    if (!snapshot.IsAccountExempt(account) ||
        !snapshot.IsSymbolExempt(symbol)) {
      return false;
    }
    return true;
  };

  auto reader = [&]() {
    std::uint64_t last_version = 0;
    std::uint64_t iterations = 0;
    for (;;) {
      const auto guard = store.Read();
      const SurveillanceConfigSnapshot& snapshot = *guard;
      if (!validate_snapshot(snapshot)) {
        failed.store(true, std::memory_order_relaxed);
        return;
      }
      if (snapshot.version < last_version) {
        failed.store(true, std::memory_order_relaxed);
        return;
      }
      last_version = snapshot.version;

      const std::uint64_t published = store.version();
      if (published == 0) {
        failed.store(true, std::memory_order_relaxed);
        return;
      }

      ++iterations;
      if ((iterations & 0x3fU) == 0) {
        std::this_thread::yield();
      }
      if ((iterations & 0x3fU) == 0 &&
          writers_done.load(std::memory_order_acquire)) {
        break;
      }
    }
  };

  std::vector<std::thread> readers;
  readers.reserve(kReaders);
  for (int i = 0; i < kReaders; ++i) {
    readers.emplace_back(reader);
  }

  std::vector<std::thread> writers;
  writers.reserve(kWriters);
  for (int i = 0; i < kWriters; ++i) {
    writers.emplace_back(writer, i);
  }
  for (auto& t : writers) {
    t.join();
  }
  writers_done.store(true, std::memory_order_release);
  for (auto& t : readers) {
    t.join();
  }

  EXPECT_FALSE(failed.load());

  std::vector<std::uint64_t> all_versions;
  all_versions.reserve(kWriters * kUpdatesPerWriter);
  for (int i = 0; i < kWriters; ++i) {
    all_versions.insert(all_versions.end(), writer_versions[i].begin(),
                        writer_versions[i].end());
  }
  ASSERT_EQ(all_versions.size(),
            static_cast<std::size_t>(kWriters * kUpdatesPerWriter));
  std::sort(all_versions.begin(), all_versions.end());
  for (std::size_t i = 0; i < all_versions.size(); ++i) {
    EXPECT_EQ(all_versions[i], 2u + i);
  }
  EXPECT_EQ(store.version(), all_versions.back());

  const auto guard = store.Read();
  EXPECT_EQ(guard->version, all_versions.back());
  EXPECT_TRUE(validate_snapshot(*guard));
}

}  // namespace
