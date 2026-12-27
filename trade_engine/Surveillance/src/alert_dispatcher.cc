#include "surveillance/alert_dispatcher.h"

#include <algorithm>
#include <limits>
#include <string>
#include <utility>
#include <vector>

namespace surveillance {
namespace {

constexpr std::uint32_t kMaxSuppressedCount =
    std::numeric_limits<std::uint32_t>::max();

std::size_t BoundedSummaryLength(const char* summary,
                                 std::size_t capacity) noexcept {
  std::size_t length = 0;
  while (length < capacity && summary[length] != '\0') {
    ++length;
  }
  return length;
}

}  // namespace

AlertDispatcher::AlertDispatcher(ISurveillanceSink& downstream,
                                 AlertDispatcherConfig config)
    : AlertDispatcher(&downstream, std::move(config)) {}

AlertDispatcher::AlertDispatcher(ISurveillanceSink* downstream,
                                 AlertDispatcherConfig config)
    : downstream_(downstream),
      config_(std::move(config)),
      cooldowns_(config_.max_cooldown_entries) {}

AlertCooldownKey AlertDispatcher::MakeKey(const AlertEvent& alert) noexcept {
  AlertCooldownKey key{};
  key.rule = alert.rule;
  key.symbol_id = alert.symbol_id;
  if (alert.rule == RuleKind::kWashTrade) {
    const auto canonical =
        CanonicalAccountPair(alert.account_id, alert.counterparty_id);
    key.account_id = canonical.first;
    key.counterparty_id = canonical.second;
  } else {
    key.account_id = alert.account_id;
    key.counterparty_id = alert.counterparty_id;
  }
  return key;
}

// Overflow-safe expiry test:
//   expired iff now_ns >= last_emit_ts_ns + cooldown_ns
// evaluated as (now_ns >= last_emit_ts_ns && now_ns - last_emit_ts_ns >=
// cooldown_ns) so neither the addition nor the subtraction can overflow or
// underflow. Backwards timestamps (now_ns < last_emit_ts_ns) are treated as
// still within the active cooldown and are suppressed safely.
bool AlertDispatcher::IsExpired(std::uint64_t now_ns,
                                std::uint64_t last_emit_ts_ns,
                                std::uint64_t cooldown_ns) noexcept {
  if (cooldown_ns == 0) {
    return true;
  }
  if (now_ns < last_emit_ts_ns) {
    return false;
  }
  return now_ns - last_emit_ts_ns >= cooldown_ns;
}

void AlertDispatcher::InitializeEntry(CooldownEntry& entry,
                                      const AlertEvent& alert) noexcept {
  entry.last_emit_ts_ns = alert.ts_ns;
  entry.last_ts_ns = alert.ts_ns;
  entry.suppressed_count = 0;
  entry.suppressed_evidence_start = 0;
  entry.suppressed_evidence_end = 0;
  entry.max_severity = alert.severity;
  entry.max_score = alert.score;
  entry.last_alert = alert;
}

void AlertDispatcher::AccumulateSuppressed(CooldownEntry& entry,
                                           const AlertEvent& alert) noexcept {
  if (entry.suppressed_count == 0) {
    entry.suppressed_evidence_start = alert.evidence_seq_start;
    entry.suppressed_evidence_end = alert.evidence_seq_end;
    entry.max_severity = alert.severity;
    entry.max_score = alert.score;
  } else {
    entry.suppressed_evidence_start =
        std::min(entry.suppressed_evidence_start, alert.evidence_seq_start);
    entry.suppressed_evidence_end =
        std::max(entry.suppressed_evidence_end, alert.evidence_seq_end);
    if (static_cast<std::uint8_t>(alert.severity) >
        static_cast<std::uint8_t>(entry.max_severity)) {
      entry.max_severity = alert.severity;
    }
    entry.max_score = std::max(entry.max_score, alert.score);
  }
  if (entry.suppressed_count < kMaxSuppressedCount) {
    ++entry.suppressed_count;
  }
  entry.last_ts_ns = std::max(entry.last_ts_ns, alert.ts_ns);
  entry.last_alert = alert;
}

AlertEvent AlertDispatcher::BuildSummaryAlert(const AlertCooldownKey& key,
                                              const CooldownEntry& entry) {
  AlertEvent summary = entry.last_alert;
  summary.rule = key.rule;
  summary.account_id = key.account_id;
  summary.counterparty_id = key.counterparty_id;
  summary.symbol_id = key.symbol_id;
  summary.ts_ns = entry.last_ts_ns;
  summary.evidence_seq_start = entry.suppressed_evidence_start;
  summary.evidence_seq_end = entry.suppressed_evidence_end;
  summary.suppressed_count = entry.suppressed_count;
  summary.severity = entry.max_severity;
  summary.score = entry.max_score;

  const char* base = entry.last_alert.summary;
  const std::size_t base_len =
      BoundedSummaryLength(base, sizeof(entry.last_alert.summary));
  std::string suffix = " [suppressed=";
  suffix += std::to_string(entry.suppressed_count);
  suffix += "]";
  constexpr std::size_t kMaxChars = sizeof(summary.summary) - 1;
  std::size_t keep = base_len;
  if (suffix.size() < kMaxChars) {
    keep = std::min(keep, kMaxChars - suffix.size());
  }
  std::string text(base, keep);
  text += suffix;
  CopySummary(summary, text);
  return summary;
}

void AlertDispatcher::Emit(const AlertEvent& alert) {
  if (downstream_ != nullptr) {
    downstream_->OnAlert(alert);
  }
}

void AlertDispatcher::OnAlert(const AlertEvent& alert) {
  if (alert.rule == RuleKind::kSurveillanceGap ||
      config_.max_cooldown_entries == 0) {
    Emit(alert);
    return;
  }

  const std::uint64_t cooldown_ns = config_.CooldownFor(alert.rule);
  if (cooldown_ns == 0) {
    Emit(alert);
    return;
  }

  const AlertCooldownKey key = MakeKey(alert);
  CooldownEntry* entry = cooldowns_.Find(key);
  if (entry == nullptr) {
    AlertEvent evicted_summary{};
    bool has_evicted_summary = false;
    if (cooldowns_.size() >= cooldowns_.max_entries()) {
      const auto* oldest = cooldowns_.PeekOldest();
      if (oldest != nullptr && oldest->second.suppressed_count > 0) {
        evicted_summary =
            BuildSummaryAlert(oldest->first, oldest->second);
        has_evicted_summary = true;
      }
    }

    CooldownEntry& created = cooldowns_.GetOrCreate(key);
    InitializeEntry(created, alert);

    AlertEvent out = alert;
    out.suppressed_count = 0;
    if (has_evicted_summary) {
      ++evicted_pending_suppressed_;
      Emit(evicted_summary);
    }
    Emit(out);
    return;
  }

  if (!IsExpired(alert.ts_ns, entry->last_emit_ts_ns, cooldown_ns)) {
    AccumulateSuppressed(*entry, alert);
    return;
  }

  AlertEvent out = alert;
  out.suppressed_count = entry->suppressed_count;
  InitializeEntry(*entry, alert);
  Emit(out);
}

void AlertDispatcher::Flush() {
  std::vector<AlertEvent> summaries;
  cooldowns_.ForEach([&summaries](const AlertCooldownKey& key,
                                  CooldownEntry& entry) {
    if (entry.suppressed_count == 0) {
      return;
    }
    summaries.push_back(BuildSummaryAlert(key, entry));
    entry.suppressed_count = 0;
    entry.suppressed_evidence_start = 0;
    entry.suppressed_evidence_end = 0;
    // last_emit_ts_ns is intentionally preserved so the active cooldown
    // window continues and repeated Flush() calls are idempotent.
  });
  for (const auto& summary : summaries) {
    Emit(summary);
  }
}

void AlertDispatcher::Clear() noexcept {
  cooldowns_.Clear();
  evicted_pending_suppressed_ = 0;
}

}  // namespace surveillance
