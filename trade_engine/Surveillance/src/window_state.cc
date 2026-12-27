#include "surveillance/window_state.h"

namespace surveillance {

WindowStateIndex::WindowStateIndex(WindowStateLimits limits)
    : limits_(limits),
      accounts_(limits.max_accounts),
      symbols_(limits.max_symbols),
      account_pairs_(limits.max_account_pairs),
      orders_(limits.max_orders) {}

AccountWindowState& WindowStateIndex::GetOrCreateAccount(
    trading::AccountId account_id) {
  return accounts_.GetOrCreateWithReset(
      account_id,
      [this] {
        return AccountWindowState(limits_.window_ns,
                                  limits_.max_events_per_window);
      },
      [this](AccountWindowState& state) noexcept {
        state.Reset(limits_.window_ns, limits_.max_events_per_window);
      });
}

AccountWindowState* WindowStateIndex::FindAccount(
    trading::AccountId account_id) {
  return accounts_.Find(account_id);
}

const AccountWindowState* WindowStateIndex::FindAccount(
    trading::AccountId account_id) const {
  return accounts_.Find(account_id);
}

SymbolWindowState& WindowStateIndex::GetOrCreateSymbol(
    trading::SymbolId symbol_id) {
  return symbols_.GetOrCreateWithReset(
      symbol_id,
      [this] {
        return SymbolWindowState(limits_.window_ns,
                                 limits_.max_events_per_window);
      },
      [this](SymbolWindowState& state) noexcept {
        state.Reset(limits_.window_ns, limits_.max_events_per_window);
      });
}

SymbolWindowState* WindowStateIndex::FindSymbol(trading::SymbolId symbol_id) {
  return symbols_.Find(symbol_id);
}

const SymbolWindowState* WindowStateIndex::FindSymbol(
    trading::SymbolId symbol_id) const {
  return symbols_.Find(symbol_id);
}

AccountPairWindowState& WindowStateIndex::GetOrCreateAccountPair(
    trading::AccountId a, trading::AccountId b) {
  const AccountPairKey key = MakeAccountPairKey(a, b);
  return account_pairs_.GetOrCreateWithReset(
      key,
      [this] {
        return AccountPairWindowState(limits_.window_ns,
                                      limits_.max_events_per_window);
      },
      [this](AccountPairWindowState& state) noexcept {
        state.Reset(limits_.window_ns, limits_.max_events_per_window);
      });
}

AccountPairWindowState* WindowStateIndex::FindAccountPair(
    trading::AccountId a, trading::AccountId b) {
  return account_pairs_.Find(MakeAccountPairKey(a, b));
}

const AccountPairWindowState* WindowStateIndex::FindAccountPair(
    trading::AccountId a, trading::AccountId b) const {
  return account_pairs_.Find(MakeAccountPairKey(a, b));
}

void WindowStateIndex::RecordOrderSubmit(trading::OrderId order_id,
                                         const OrderSubmitInfo& info) {
  orders_.Insert(order_id, info);
}

OrderSubmitInfo* WindowStateIndex::FindOrder(trading::OrderId order_id) {
  return orders_.Find(order_id);
}

const OrderSubmitInfo* WindowStateIndex::FindOrder(
    trading::OrderId order_id) const {
  return orders_.Find(order_id);
}

bool WindowStateIndex::EraseOrder(trading::OrderId order_id) {
  return orders_.Erase(order_id);
}

void WindowStateIndex::ClearAll() {
  accounts_.Clear();
  symbols_.Clear();
  account_pairs_.Clear();
  orders_.Clear();
}

std::size_t WindowStateIndex::account_count() const noexcept {
  return accounts_.size();
}

std::size_t WindowStateIndex::symbol_count() const noexcept {
  return symbols_.size();
}

std::size_t WindowStateIndex::account_pair_count() const noexcept {
  return account_pairs_.size();
}

std::size_t WindowStateIndex::order_count() const noexcept {
  return orders_.size();
}

std::uint64_t WindowStateIndex::account_evictions() const noexcept {
  return accounts_.eviction_count();
}

std::uint64_t WindowStateIndex::symbol_evictions() const noexcept {
  return symbols_.eviction_count();
}

std::uint64_t WindowStateIndex::account_pair_evictions() const noexcept {
  return account_pairs_.eviction_count();
}

std::uint64_t WindowStateIndex::order_evictions() const noexcept {
  return orders_.eviction_count();
}

}  // namespace surveillance
