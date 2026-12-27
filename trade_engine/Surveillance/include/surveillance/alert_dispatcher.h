#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>

#include "surveillance/event_adapter.h"
#include "surveillance/types.h"
#include "surveillance/window_state.h"

namespace surveillance {

// Cooldown policy for AlertDispatcher.
// `cooldown_ns == 0` (either default or per-rule override) disables cooldown
// suppression for that rule and forwards every alert immediately.
// `max_cooldown_entries == 0` disables the cooldown table entirely (no
// tracking, all alerts forwarded).
struct AlertDispatcherConfig {
  static constexpr std::size_t kRuleKindCount = 7;

  std::uint64_t default_cooldown_ns{1'000'000'000ULL};
  std::size_t max_cooldown_entries{65'536};

  std::array<std::uint64_t, kRuleKindCount> per_rule_cooldown_ns{};
  std::array<bool, kRuleKindCount> has_per_rule_cooldown{};

  void SetRuleCooldown(RuleKind rule, std::uint64_t cooldown_ns) noexcept {
    const std::size_t index = static_cast<std::size_t>(rule);
    if (index < kRuleKindCount) {
      per_rule_cooldown_ns[index] = cooldown_ns;
      has_per_rule_cooldown[index] = true;
    }
  }

  void ClearRuleCooldown(RuleKind rule) noexcept {
    const std::size_t index = static_cast<std::size_t>(rule);
    if (index < kRuleKindCount) {
      per_rule_cooldown_ns[index] = 0;
      has_per_rule_cooldown[index] = false;
    }
  }

  [[nodiscard]] bool HasRuleCooldown(RuleKind rule) const noexcept {
    const std::size_t index = static_cast<std::size_t>(rule);
    return index < kRuleKindCount && has_per_rule_cooldown[index];
  }

  [[nodiscard]] std::uint64_t CooldownFor(RuleKind rule) const noexcept {
    const std::size_t index = static_cast<std::size_t>(rule);
    if (index < kRuleKindCount && has_per_rule_cooldown[index]) {
      return per_rule_cooldown_ns[index];
    }
    return default_cooldown_ns;
  }
};

static_assert(static_cast<std::size_t>(RuleKind::kSurveillanceGap) + 1 ==
              AlertDispatcherConfig::kRuleKindCount);

// Strict cooldown identity: (rule, account_id, counterparty_id, symbol_id).
// For RuleKind::kWashTrade the account pair is canonicalized via
// CanonicalAccountPair so A<->B and B<->A share a bucket while A<->B and
// A<->C remain independent.
struct AlertCooldownKey {
  RuleKind rule{RuleKind::kSpoofing};
  trading::AccountId account_id{0};
  trading::AccountId counterparty_id{0};
  trading::SymbolId symbol_id{0};

  bool operator==(const AlertCooldownKey&) const = default;
};

struct AlertCooldownKeyHash {
  std::size_t operator()(const AlertCooldownKey& key) const noexcept {
    std::size_t seed = std::hash<std::uint8_t>{}(
        static_cast<std::uint8_t>(key.rule));
    auto combine = [&seed](std::size_t value) {
      constexpr std::size_t kMix =
          static_cast<std::size_t>(0x9e3779b97f4a7c15ULL);
      seed ^= value + kMix + (seed << 6) + (seed >> 2);
    };
    combine(std::hash<trading::AccountId>{}(key.account_id));
    combine(std::hash<trading::AccountId>{}(key.counterparty_id));
    combine(std::hash<trading::SymbolId>{}(key.symbol_id));
    return seed;
  }
};

// Alert governance layer: deduplicates repeated alerts per cooldown bucket,
// tracks suppressed counts across the cooldown window and emits accurate
// summaries on cooldown expiry / Flush() / LRU eviction.
//
// Semantics:
//   * First alert for a key is emitted immediately with suppressed_count == 0
//     and starts the cooldown window at alert.ts_ns.
//   * Alerts inside the cooldown window are suppressed; suppressed_count is
//     incremented (saturating at UINT32_MAX) and the evidence range, max
//     severity/score and last timestamp are accumulated.
//   * Once alert.ts_ns reaches last_emit_ts_ns + cooldown_ns (overflow-safe),
//     the new alert is emitted carrying the accumulated suppressed_count and
//     the window resets. Cooldown-expiry alerts are the new alert itself and
//     do not merge max_severity/max_score or the suppressed evidence range.
//   * RuleKind::kSurveillanceGap is a compliance audit signal and is always
//     forwarded immediately; it never enters the cooldown table.
//   * Flush() emits one summary alert for every bucket with pending
//     suppressed_count > 0, then clears the pending counter so repeated
//     Flush() calls are idempotent. Flush() and LRU-eviction summary alerts
//     carry the merged max_severity, max_score and
//     [suppressed_evidence_start, suppressed_evidence_end] evidence range.
//   * When the global LRU cap is reached, an evicted bucket with pending
//     suppressed_count >= 1 emits a summary alert before the new bucket is
//     installed, so suppressed counts are never silently dropped.
//
// Not thread-safe: single-threaded or externally synchronized.
class AlertDispatcher : public ISurveillanceSink {
 public:
  explicit AlertDispatcher(ISurveillanceSink& downstream,
                           AlertDispatcherConfig config = {});
  explicit AlertDispatcher(ISurveillanceSink* downstream,
                           AlertDispatcherConfig config = {});

  void OnAlert(const AlertEvent& alert) override;

  void Flush();

  // Clears all cooldown entries and resets eviction counters.
  void Clear() noexcept;

  [[nodiscard]] std::size_t cooldown_entry_count() const noexcept {
    return cooldowns_.size();
  }

  [[nodiscard]] std::uint64_t evicted_entry_count() const noexcept {
    return cooldowns_.eviction_count();
  }

  // Number of evicted buckets that still had pending suppressed alerts and
  // therefore emitted a summary alert during eviction.
  [[nodiscard]] std::uint64_t evicted_pending_suppressed_count() const noexcept {
    return evicted_pending_suppressed_;
  }

  [[nodiscard]] const AlertDispatcherConfig& config() const noexcept {
    return config_;
  }

 private:
  struct CooldownEntry {
    std::uint64_t last_emit_ts_ns{0};
    std::uint64_t last_ts_ns{0};
    std::uint32_t suppressed_count{0};
    std::uint64_t suppressed_evidence_start{0};
    std::uint64_t suppressed_evidence_end{0};
    Severity max_severity{Severity::kInfo};
    double max_score{0.0};
    AlertEvent last_alert{};
  };

  static AlertCooldownKey MakeKey(const AlertEvent& alert) noexcept;
  static bool IsExpired(std::uint64_t now_ns, std::uint64_t last_emit_ts_ns,
                        std::uint64_t cooldown_ns) noexcept;
  static AlertEvent BuildSummaryAlert(const AlertCooldownKey& key,
                                      const CooldownEntry& entry);
  static void InitializeEntry(CooldownEntry& entry,
                              const AlertEvent& alert) noexcept;
  static void AccumulateSuppressed(CooldownEntry& entry,
                                   const AlertEvent& alert) noexcept;

  void Emit(const AlertEvent& alert);

  ISurveillanceSink* downstream_{nullptr};
  AlertDispatcherConfig config_;
  BoundedLruMap<AlertCooldownKey, CooldownEntry, AlertCooldownKeyHash>
      cooldowns_;
  std::uint64_t evicted_pending_suppressed_{0};
};

}  // namespace surveillance
