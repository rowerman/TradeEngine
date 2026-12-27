#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <unordered_map>
#include <utility>

#include "common_ds/double_buffer.h"
#include "margin/risk_tier.h"
#include "margin/types.h"

namespace margin {

struct SymbolMarginParams {
  InstrumentSpec spec;
  RiskTierTable risk_tiers;
  Bps close_fee_bps{0};

  [[nodiscard]] bool IsValid() const noexcept {
    if (!spec.IsValid() || close_fee_bps < 0 || close_fee_bps >= kBpsScale) {
      return false;
    }
    if (RiskTierTable::Validate(risk_tiers.tiers()).status !=
        RiskTierStatus::kOk) {
      return false;
    }
    for (const RiskTier& tier : risk_tiers.tiers()) {
      if (tier.close_fee_bps != close_fee_bps) {
        return false;
      }
    }
    return true;
  }
};

struct MarginParamSnapshot {
  std::uint64_t version{0};
  std::unordered_map<SymbolId, SymbolMarginParams> symbols;

  [[nodiscard]] const SymbolMarginParams* Find(
      SymbolId symbol_id) const noexcept {
    const auto it = symbols.find(symbol_id);
    return it == symbols.end() ? nullptr : &it->second;
  }

  [[nodiscard]] bool IsValid() const noexcept {
    for (const auto& [symbol_id, params] : symbols) {
      if (symbol_id != params.spec.symbol_id || !params.IsValid()) {
        return false;
      }
    }
    return true;
  }
};

enum class [[nodiscard]] ParamUpdateStatus : std::uint8_t {
  kOk = 0,
  kInvalidSnapshot,
};

class MarginParamStore {
 public:
  static constexpr std::size_t kDefaultBatchSize = 256;

  MarginParamStore() : buffer_(MarginParamSnapshot{}) {}

  explicit MarginParamStore(MarginParamSnapshot initial)
      : buffer_(ValidateInitial(std::move(initial))) {}

  MarginParamStore(const MarginParamStore&) = delete;
  MarginParamStore& operator=(const MarginParamStore&) = delete;
  MarginParamStore(MarginParamStore&&) = delete;
  MarginParamStore& operator=(MarginParamStore&&) = delete;

  [[nodiscard]] common_ds::DoubleBuffer<MarginParamSnapshot>::ReadGuard
  AcquireRead() const noexcept {
    return buffer_.AcquireRead();
  }

  // Deep-copies the symbol map and tier vectors under ReadGuard. Hot MTM loops
  // should prefer ForEachInBatches or a short-lived AcquireRead().
  [[nodiscard]] MarginParamSnapshot SnapshotCopy() const {
    const auto guard = AcquireRead();
    return *guard;
  }

  // Callers must serialize updates externally (single writer) and supply
  // monotonically increasing snapshot versions.
  [[nodiscard]] ParamUpdateStatus TryUpdate(
      const MarginParamSnapshot& next) {
    if (!next.IsValid()) {
      return ParamUpdateStatus::kInvalidSnapshot;
    }
    buffer_.Update(next);
    return ParamUpdateStatus::kOk;
  }

  // fn receives a snapshot under an active ReadGuard and must NOT call
  // TryUpdate(), which would self-deadlock.
  template <typename Item, typename Fn>
  void ForEachInBatches(std::span<const Item> items, Fn&& fn,
                        std::size_t batch_size = kDefaultBatchSize) const {
    if (batch_size == 0) {
      batch_size = kDefaultBatchSize;
    }
    std::size_t offset = 0;
    while (offset < items.size()) {
      const std::size_t end =
          offset + std::min(batch_size, items.size() - offset);
      {
        const auto guard = AcquireRead();
        for (std::size_t i = offset; i < end; ++i) {
          fn(items[i], *guard);
        }
      }
      offset = end;
    }
  }

  [[nodiscard]] std::uint64_t CurrentVersion() const noexcept {
    const auto guard = AcquireRead();
    return guard->version;
  }

 private:
  static MarginParamSnapshot ValidateInitial(MarginParamSnapshot initial) {
    if (!initial.IsValid()) {
      throw std::invalid_argument("invalid initial MarginParamSnapshot");
    }
    return initial;
  }

  common_ds::DoubleBuffer<MarginParamSnapshot> buffer_;
};

}  // namespace margin
