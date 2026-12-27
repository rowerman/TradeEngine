#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <iterator>
#include <list>
#include <unordered_map>
#include <utility>

#include "surveillance/event_time_window.h"
#include "surveillance/types.h"

namespace surveillance {

// Global hard-capped LRU map: O(1) lookup, insert, touch and eviction.
// `max_entries == 0` disables storage safely (all inserts/finds are no-ops);
// this is distinct from EventTimeWindow where 0 means unlimited.
// Not thread-safe: single-threaded or externally synchronized.
template <typename Key, typename Value, typename Hash = std::hash<Key>>
class BoundedLruMap {
 public:
  explicit BoundedLruMap(std::size_t max_entries = 0)
      : max_entries_(max_entries) {}

  // Returns a pointer to the value if present and refreshes its recency.
  Value* Find(const Key& key) {
    auto it = index_.find(key);
    if (it == index_.end()) {
      return nullptr;
    }
    TouchIterator(it->second);
    return &it->second->second;
  }

  // Const lookup does not affect recency.
  const Value* Find(const Key& key) const {
    auto it = index_.find(key);
    if (it == index_.end()) {
      return nullptr;
    }
    return &it->second->second;
  }

  bool Touch(const Key& key) { return Find(key) != nullptr; }

  // Returns the existing value (refreshing recency) or default-constructs and
  // inserts a new entry, evicting the LRU entry when at capacity.
  Value& GetOrCreate(const Key& key) {
    return GetOrCreateWith(key, [] { return Value{}; });
  }

  // Same as GetOrCreate but constructs a missing value via `factory`.
  template <typename Factory>
  Value& GetOrCreateWith(const Key& key, Factory&& factory) {
    return GetOrCreateWithReset(
        key, std::forward<Factory>(factory),
        [](Value& value) { value = Value{}; });
  }

  // Same as GetOrCreateWith, but when at capacity the recycled LRU entry is
  // reset in place via `reset(value)` instead of being destroyed and
  // reallocated. `reset` runs before any structural mutation, so a throw
  // leaves list_ and index_ in sync. The eviction counter is incremented only
  // once replacement succeeds.
  template <typename Factory, typename Reset>
  Value& GetOrCreateWithReset(const Key& key, Factory&& factory,
                              Reset&& reset) {
    if (max_entries_ == 0) {
      disabled_ = factory();
      return disabled_;
    }
    auto it = index_.find(key);
    if (it != index_.end()) {
      TouchIterator(it->second);
      return it->second->second;
    }
    if (list_.size() < max_entries_) {
      list_.emplace_front(key, factory());
      try {
        index_.emplace(key, list_.begin());
      } catch (...) {
        list_.pop_front();
        throw;
      }
      return list_.front().second;
    }
    return RecycleOldest(
        key, [&](Value& value) { reset(value); });
  }

  // Inserts or overwrites `key`, refreshing its recency.
  Value& Insert(const Key& key, Value value) {
    if (max_entries_ == 0) {
      disabled_ = std::move(value);
      return disabled_;
    }
    auto it = index_.find(key);
    if (it != index_.end()) {
      it->second->second = std::move(value);
      TouchIterator(it->second);
      return it->second->second;
    }
    if (list_.size() < max_entries_) {
      list_.emplace_front(key, std::move(value));
      try {
        index_.emplace(key, list_.begin());
      } catch (...) {
        list_.pop_front();
        throw;
      }
      return list_.front().second;
    }
    return RecycleOldest(key, [&](Value& target) {
      target = std::move(value);
    });
  }

  bool Erase(const Key& key) {
    auto it = index_.find(key);
    if (it == index_.end()) {
      return false;
    }
    list_.erase(it->second);
    index_.erase(it);
    return true;
  }

  // Returns the least-recently-used entry without refreshing its recency.
  [[nodiscard]] const std::pair<Key, Value>* PeekOldest() const noexcept {
    return list_.empty() ? nullptr : &list_.back();
  }

  // Visits every entry; callers must not mutate the map during iteration.
  template <typename Fn>
  void ForEach(Fn&& fn) {
    for (auto& entry : list_) {
      fn(entry.first, entry.second);
    }
  }

  // Removes all entries and resets the eviction counter.
  void Clear() noexcept {
    list_.clear();
    index_.clear();
    eviction_count_ = 0;
  }

  [[nodiscard]] std::size_t size() const noexcept { return index_.size(); }

  [[nodiscard]] bool empty() const noexcept { return index_.empty(); }

  [[nodiscard]] std::size_t max_entries() const noexcept {
    return max_entries_;
  }

  [[nodiscard]] std::uint64_t eviction_count() const noexcept {
    return eviction_count_;
  }

 private:
  using ListType = std::list<std::pair<Key, Value>>;
  using IndexType =
      std::unordered_map<Key, typename ListType::iterator, Hash>;

  void TouchIterator(typename ListType::iterator it) {
    list_.splice(list_.begin(), list_, it);
  }

  // Replaces the LRU (back) entry with `key`, recycling both the list node and
  // the unordered_map node handle. `prepare` initializes the recycled value in
  // place and is invoked before any structural mutation so that a throw there
  // leaves list_ and index_ consistent.
  template <typename Prepare>
  Value& RecycleOldest(const Key& key, Prepare&& prepare) {
    auto old_it = std::prev(list_.end());
    const Key old_key = old_it->first;
    const Key new_key = key;
    prepare(old_it->second);

    auto nh = index_.extract(old_key);
    if (!nh) {
      // Defensive fallback; list_ and index_ are normally always in sync.
      old_it->first = new_key;
      list_.splice(list_.begin(), list_, old_it);
      try {
        index_.emplace(old_it->first, list_.begin());
      } catch (...) {
        old_it->first = old_key;
        list_.splice(list_.end(), list_, old_it);
        throw;
      }
      ++eviction_count_;
      return list_.front().second;
    }

    try {
      old_it->first = new_key;
      list_.splice(list_.begin(), list_, old_it);
      nh.key() = new_key;
      nh.mapped() = list_.begin();
      index_.insert(std::move(nh));
    } catch (...) {
      // Best-effort rollback: restore the original node, key and LRU position.
      old_it->first = old_key;
      list_.splice(list_.end(), list_, old_it);
      nh.key() = old_key;
      nh.mapped() = old_it;
      index_.insert(std::move(nh));
      throw;
    }
    ++eviction_count_;
    return list_.front().second;
  }

  ListType list_;
  IndexType index_;
  Value disabled_{};
  std::size_t max_entries_{0};
  std::uint64_t eviction_count_{0};
};

// Canonical unordered account pair {min(a,b), max(a,b)}.
struct AccountPairKey {
  trading::AccountId first{0};
  trading::AccountId second{0};
  bool operator==(const AccountPairKey&) const = default;
};

inline AccountPairKey MakeAccountPairKey(trading::AccountId a,
                                         trading::AccountId b) noexcept {
  const auto canonical = CanonicalAccountPair(a, b);
  return AccountPairKey{canonical.first, canonical.second};
}

struct AccountPairKeyHash {
  std::size_t operator()(const AccountPairKey& key) const noexcept {
    const std::size_t h1 = std::hash<trading::AccountId>{}(key.first);
    const std::size_t h2 = std::hash<trading::AccountId>{}(key.second);
    constexpr std::size_t kMix =
        static_cast<std::size_t>(0x9e3779b97f4a7c15ULL);
    return h1 ^ (h2 + kMix + (h1 << 6) + (h1 >> 2));
  }
};

struct OrderSubmitInfo {
  std::uint64_t submit_ts_ns{0};
  trading::AccountId account_id{0};
  trading::SymbolId symbol_id{0};
  trading::Side side{trading::Side::kBuy};
  trading::Price price{0};
  trading::Qty qty{0};
};

struct WindowStateLimits {
  std::size_t max_accounts{16384};
  std::size_t max_symbols{4096};
  std::size_t max_account_pairs{65536};
  std::size_t max_orders{131072};
  std::uint64_t window_ns{60'000'000'000ULL};
  std::size_t max_events_per_window{256};
};

struct AccountWindowState {
  AccountWindowState() = default;
  AccountWindowState(std::uint64_t window_ns, std::size_t max_events)
      : order_events(window_ns, max_events),
        cancel_events(window_ns, max_events),
        trade_events(window_ns, max_events) {}

  void Reset(std::uint64_t window_ns, std::size_t max_events) noexcept {
    order_events.Reset(window_ns, max_events);
    cancel_events.Reset(window_ns, max_events);
    trade_events.Reset(window_ns, max_events);
    net_position = 0;
  }

  EventTimeWindow order_events;
  EventTimeWindow cancel_events;
  EventTimeWindow trade_events;
  std::int64_t net_position{0};
};

struct SymbolWindowState {
  SymbolWindowState() = default;
  SymbolWindowState(std::uint64_t window_ns, std::size_t max_events)
      : trade_events(window_ns, max_events) {}

  void Reset(std::uint64_t window_ns, std::size_t max_events) noexcept {
    trade_events.Reset(window_ns, max_events);
    total_volume = 0;
  }

  EventTimeWindow trade_events;
  std::uint64_t total_volume{0};
};

struct AccountPairWindowState {
  AccountPairWindowState() = default;
  AccountPairWindowState(std::uint64_t window_ns, std::size_t max_events)
      : mutual_trades(window_ns, max_events) {}

  void Reset(std::uint64_t window_ns, std::size_t max_events) noexcept {
    mutual_trades.Reset(window_ns, max_events);
    a_to_b_qty = 0;
    b_to_a_qty = 0;
  }

  EventTimeWindow mutual_trades;
  std::uint64_t a_to_b_qty{0};
  std::uint64_t b_to_a_qty{0};
};

// Global hard-capped LRU state index for accounts, symbols, canonical account
// pairs and submitted orders. Every table has a hard entry cap; overflowing
// entries are evicted least-recently-used so memory stays bounded regardless of
// input cardinality. Not thread-safe: single-threaded or externally
// synchronized.
class WindowStateIndex {
 public:
  explicit WindowStateIndex(WindowStateLimits limits = {});

  AccountWindowState& GetOrCreateAccount(trading::AccountId account_id);
  AccountWindowState* FindAccount(trading::AccountId account_id);
  const AccountWindowState* FindAccount(trading::AccountId account_id) const;

  SymbolWindowState& GetOrCreateSymbol(trading::SymbolId symbol_id);
  SymbolWindowState* FindSymbol(trading::SymbolId symbol_id);
  const SymbolWindowState* FindSymbol(trading::SymbolId symbol_id) const;

  AccountPairWindowState& GetOrCreateAccountPair(trading::AccountId a,
                                                 trading::AccountId b);
  AccountPairWindowState* FindAccountPair(trading::AccountId a,
                                          trading::AccountId b);
  const AccountPairWindowState* FindAccountPair(trading::AccountId a,
                                                trading::AccountId b) const;

  void RecordOrderSubmit(trading::OrderId order_id,
                         const OrderSubmitInfo& info);
  OrderSubmitInfo* FindOrder(trading::OrderId order_id);
  const OrderSubmitInfo* FindOrder(trading::OrderId order_id) const;
  bool EraseOrder(trading::OrderId order_id);

  void ClearAll();

  [[nodiscard]] std::size_t account_count() const noexcept;
  [[nodiscard]] std::size_t symbol_count() const noexcept;
  [[nodiscard]] std::size_t account_pair_count() const noexcept;
  [[nodiscard]] std::size_t order_count() const noexcept;

  [[nodiscard]] std::uint64_t account_evictions() const noexcept;
  [[nodiscard]] std::uint64_t symbol_evictions() const noexcept;
  [[nodiscard]] std::uint64_t account_pair_evictions() const noexcept;
  [[nodiscard]] std::uint64_t order_evictions() const noexcept;

  [[nodiscard]] const WindowStateLimits& limits() const noexcept {
    return limits_;
  }

 private:
  WindowStateLimits limits_;
  BoundedLruMap<trading::AccountId, AccountWindowState> accounts_;
  BoundedLruMap<trading::SymbolId, SymbolWindowState> symbols_;
  BoundedLruMap<AccountPairKey, AccountPairWindowState, AccountPairKeyHash>
      account_pairs_;
  BoundedLruMap<trading::OrderId, OrderSubmitInfo> orders_;
};

}  // namespace surveillance
