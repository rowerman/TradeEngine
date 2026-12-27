#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_set>

#include "common_ds/double_buffer.h"
#include "surveillance/detectors/auction_detector.h"
#include "surveillance/detectors/cancel_ratio_detector.h"
#include "surveillance/detectors/layering_detector.h"
#include "surveillance/detectors/momentum_detector.h"
#include "surveillance/detectors/spoofing_detector.h"
#include "surveillance/detectors/wash_trade_detector.h"
#include "surveillance/types.h"
#include "trading_common/types.h"

namespace surveillance {

// Immutable hot-reloadable configuration snapshot. All rule thresholds,
// enable flags and whitelist exemptions travel together so readers observe a
// single consistent version.
struct SurveillanceConfigSnapshot {
  std::uint64_t version{1};

  bool enable_spoofing{true};
  bool enable_wash_trade{true};
  bool enable_layering{true};
  bool enable_momentum_ignition{true};
  bool enable_cancel_ratio{true};
  bool enable_auction{true};

  SpoofingConfig spoofing{};
  WashTradeConfig wash_trade{};
  LayeringConfig layering{};
  MomentumIgnitionConfig momentum_ignition{};
  CancelRatioConfig cancel_ratio{};
  AuctionConfig auction{};

  std::unordered_set<trading::AccountId> exempt_accounts;
  std::unordered_set<trading::SymbolId> exempt_symbols;
  std::unordered_set<std::uint64_t> exempt_groups;

  [[nodiscard]] bool IsAccountExempt(
      trading::AccountId account_id) const noexcept {
    return exempt_accounts.find(account_id) != exempt_accounts.end();
  }

  [[nodiscard]] bool IsSymbolExempt(
      trading::SymbolId symbol_id) const noexcept {
    return exempt_symbols.find(symbol_id) != exempt_symbols.end();
  }

  [[nodiscard]] bool IsGroupExempt(std::uint64_t group_id) const noexcept {
    return exempt_groups.find(group_id) != exempt_groups.end();
  }

  // kSurveillanceGap is a compliance audit signal and can never be disabled.
  [[nodiscard]] bool IsRuleEnabled(RuleKind rule) const noexcept;
};

// Validates all detector thresholds. Rejects NaN/Inf/negative values and
// writes a descriptive message into *error when supplied.
[[nodiscard]] bool ValidateConfig(const SurveillanceConfigSnapshot& snapshot,
                                  std::string* error = nullptr);

class SurveillanceConfigStore {
 public:
  explicit SurveillanceConfigStore(SurveillanceConfigSnapshot initial = {});

  [[nodiscard]] common_ds::DoubleBuffer<
      SurveillanceConfigSnapshot>::ReadGuard
  Read() const noexcept {
    return buffer_.AcquireRead();
  }

  // Sanitizes, assigns a monotonic version, and atomically publishes next.
  // Returns the newly assigned version.
  std::uint64_t Update(SurveillanceConfigSnapshot next);

  [[nodiscard]] std::uint64_t version() const noexcept {
    return published_version_.load(std::memory_order_acquire);
  }

  // Replaces non-finite/negative thresholds with safe defaults. Never throws
  // on invalid threshold values.
  static SurveillanceConfigSnapshot Sanitize(
      SurveillanceConfigSnapshot snapshot);

 private:
  common_ds::DoubleBuffer<SurveillanceConfigSnapshot> buffer_;
  std::mutex write_mutex_;
  std::uint64_t version_{1};
  std::atomic<std::uint64_t> published_version_{1};
};

}  // namespace surveillance
