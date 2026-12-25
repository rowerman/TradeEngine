#pragma once

#include <algorithm>
#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <vector>

#include "matchcore/book/order_node.h"
#include "matchcore/book/order_snapshot.h"

namespace matchcore {

// 固定容量的扁平订单索引；哈希桶开放寻址，稳定记录槽位承载快照版本。
template <std::size_t Capacity>
  requires(Capacity > 0)
class FlatOrderIndex {
 public:
  FlatOrderIndex() {
    std::fill_n(buckets_.get(), kBucketCapacity, -1);
    for (std::int32_t index = 0;
         index < static_cast<std::int32_t>(kEntryCapacity); ++index) {
      entries_[index].next_free =
          index + 1 < static_cast<std::int32_t>(kEntryCapacity)
              ? index + 1
              : -1;
    }
    free_head_ = 0;
  }

  FlatOrderIndex(const FlatOrderIndex&) = delete;
  FlatOrderIndex& operator=(const FlatOrderIndex&) = delete;
  FlatOrderIndex(FlatOrderIndex&&) = delete;
  FlatOrderIndex& operator=(FlatOrderIndex&&) = delete;

  [[nodiscard]] std::size_t size() const noexcept { return size_; }

  [[nodiscard]] bool contains(trading::OrderId order_id) const noexcept {
    return FindLocation(order_id).entry_index >= 0;
  }

  [[nodiscard]] OrderNode* find(trading::OrderId order_id) noexcept {
    const std::int32_t entry_index = FindLocation(order_id).entry_index;
    return entry_index < 0 ? nullptr : entries_[entry_index].node;
  }

  [[nodiscard]] const OrderNode* find(
      trading::OrderId order_id) const noexcept {
    const std::int32_t entry_index = FindLocation(order_id).entry_index;
    return entry_index < 0 ? nullptr : entries_[entry_index].node;
  }

  // 插入新活动订单；调用前需确认订单号不存在。
  bool emplace(trading::OrderId order_id, OrderNode* node) {
    assert(node != nullptr);
    assert(!contains(order_id));
    if (size_ >= Capacity || free_head_ < 0) {
      return false;
    }

    const std::int32_t entry_index = free_head_;
    Entry& entry = entries_[entry_index];
    free_head_ = entry.next_free;
    entry = Entry{};
    entry.key = order_id;
    entry.node = node;
    entry.active = true;
    SetBit(active_bits_, static_cast<std::size_t>(entry_index));
    InsertBucket(order_id, entry_index);
    ++size_;
    return true;
  }

  // 删除活动订单；进行中的快照仍保留该订单在快照位点的版本。
  bool erase(trading::OrderId order_id) noexcept {
    const Location location = FindLocation(order_id);
    if (location.entry_index < 0) {
      return false;
    }

    const std::int32_t entry_index = location.entry_index;
    PreserveBeforeMutation(entry_index);
    EraseBucket(location.bucket_index);

    Entry& entry = entries_[entry_index];
    entry.node = nullptr;
    entry.active = false;
    ClearBit(active_bits_, static_cast<std::size_t>(entry_index));
    --size_;
    if (!SnapshotEntryPending(static_cast<std::size_t>(entry_index))) {
      ReleaseEntry(entry_index);
    }
    return true;
  }

  // 修改订单数量前冻结快照位点版本；同一订单只冻结第一次修改前的值。
  void PreserveBeforeMutation(OrderNode* node) noexcept {
    assert(node != nullptr);
    const std::int32_t entry_index =
        FindLocation(node->order_id).entry_index;
    assert(entry_index >= 0);
    PreserveBeforeMutation(entry_index);
  }

  // 取当前活跃订单对应的稳定记录槽位，用于判断快照中的版本状态。
  template <typename Visitor>
  void ForEachActive(Visitor&& visitor) const {
    for (std::size_t index = 0; index < kEntryCapacity; ++index) {
      const Entry& entry = entries_[index];
      if (entry.active) {
        visitor(*entry.node);
      }
    }
  }

  // 从当前活跃集合建立位点快照，不复制订单内容。
  void BeginSnapshot() {
    if (snapshot_active_) {
      throw std::logic_error("订单快照尚未完成");
    }
    snapshot_bits_ = active_bits_;
    snapshot_remaining_ = size_;
    snapshot_cursor_ = 0;
    snapshot_active_ = true;
  }

  // 最多导出 max_orders 条位点订单；返回 true 表示本次快照已完成。
  bool AdvanceSnapshot(std::size_t max_orders,
                       std::vector<OrderSnapshot>& output) {
    if (!snapshot_active_) {
      return true;
    }

    std::size_t emitted = 0;
    while (emitted < max_orders && snapshot_remaining_ > 0) {
      const std::size_t entry_index = FindNextSnapshotEntry();
      assert(entry_index < kEntryCapacity);
      Entry& entry = entries_[entry_index];
      if (entry.has_frozen) {
        output.push_back(entry.frozen);
      } else {
        assert(entry.active && entry.node != nullptr);
        output.push_back(MakeSnapshot(*entry.node));
      }

      entry.has_frozen = false;
      ClearBit(snapshot_bits_, entry_index);
      --snapshot_remaining_;
      snapshot_cursor_ = entry_index + 1;
      ++emitted;
      if (!entry.active) {
        ReleaseEntry(static_cast<std::int32_t>(entry_index));
      }
    }

    if (snapshot_remaining_ == 0) {
      snapshot_active_ = false;
      return true;
    }
    return false;
  }

  [[nodiscard]] bool snapshot_active() const noexcept {
    return snapshot_active_;
  }

  // 清空全部活跃订单与快照状态，使索引回到初始空状态。
  void Clear() noexcept {
    if (size_ == 0 && !snapshot_active_) {
      return;
    }
    std::fill_n(buckets_.get(), kBucketCapacity, -1);
    for (std::size_t index = 0; index < kEntryCapacity; ++index) {
      Entry& entry = entries_[index];
      entry = Entry{};
      entry.next_free = index + 1 < kEntryCapacity
                            ? static_cast<std::int32_t>(index + 1)
                            : -1;
    }
    std::fill(active_bits_.begin(), active_bits_.end(), 0);
    std::fill(snapshot_bits_.begin(), snapshot_bits_.end(), 0);
    free_head_ = 0;
    size_ = 0;
    snapshot_cursor_ = 0;
    snapshot_remaining_ = 0;
    snapshot_active_ = false;
  }

 private:
  static constexpr std::size_t NextPowerOfTwo(std::size_t value) noexcept {
    std::size_t result = 1;
    while (result < value) {
      result <<= 1;
    }
    return result;
  }

  struct Entry {
    trading::OrderId key{0};
    OrderNode* node{nullptr};
    bool active{false};
    bool has_frozen{false};
    std::int32_t next_free{-1};
    OrderSnapshot frozen{};
  };

  struct Location {
    std::size_t bucket_index{kBucketCapacity};
    std::int32_t entry_index{-1};
  };

  static constexpr std::size_t kBucketCapacity =
      NextPowerOfTwo(std::max<std::size_t>(8, Capacity * 2));
  static constexpr std::size_t kEntryCapacity =
      NextPowerOfTwo(std::max<std::size_t>(8, Capacity * 2));
  static constexpr std::size_t kBitWordCount =
      (kEntryCapacity + 63) / 64;
  static constexpr std::size_t kBucketShift =
      64 - std::countr_zero(kBucketCapacity);

  [[nodiscard]] static OrderSnapshot MakeSnapshot(
      const OrderNode& node) noexcept {
    return {
        .seq_num = node.seq_num,
        .order_id = node.order_id,
        .account_id = node.account_id,
        .price = node.price,
        .leaves_qty = node.leaves_qty,
        .side = node.side,
    };
  }

  [[nodiscard]] Location FindLocation(
      trading::OrderId order_id) const noexcept {
    std::size_t bucket = BucketFor(order_id);
    while (buckets_[bucket] >= 0) {
      const std::int32_t entry_index = buckets_[bucket];
      const Entry& entry = entries_[entry_index];
      if (entry.active && entry.key == order_id) {
        return {.bucket_index = bucket, .entry_index = entry_index};
      }
      bucket = (bucket + 1) & (kBucketCapacity - 1);
    }
    return {};
  }

  void InsertBucket(trading::OrderId order_id,
                    std::int32_t entry_index) noexcept {
    std::size_t bucket = BucketFor(order_id);
    while (buckets_[bucket] >= 0) {
      bucket = (bucket + 1) & (kBucketCapacity - 1);
    }
    buckets_[bucket] = entry_index;
  }

  // 删除桶位后回移后续探测链，保持插入和查找使用同一探测规则。
  void EraseBucket(std::size_t hole) noexcept {
    buckets_[hole] = -1;
    std::size_t index = (hole + 1) & (kBucketCapacity - 1);
    while (buckets_[index] >= 0) {
      const std::int32_t entry_index = buckets_[index];
      const std::size_t home = BucketFor(entries_[entry_index].key);
      if (((hole - home) & (kBucketCapacity - 1)) <
          ((index - home) & (kBucketCapacity - 1))) {
        buckets_[hole] = entry_index;
        buckets_[index] = -1;
        hole = index;
      }
      index = (index + 1) & (kBucketCapacity - 1);
    }
  }

  [[nodiscard]] static std::size_t BucketFor(
      trading::OrderId order_id) noexcept {
    return static_cast<std::size_t>(
        (order_id * 11400714819323198485ULL) >> kBucketShift);
  }

  void PreserveBeforeMutation(std::int32_t entry_index) noexcept {
    if (!snapshot_active_) {
      return;
    }
    Entry& entry = entries_[entry_index];
    if (!SnapshotEntryPending(static_cast<std::size_t>(entry_index)) ||
        entry.has_frozen) {
      return;
    }
    assert(entry.active && entry.node != nullptr);
    entry.frozen = MakeSnapshot(*entry.node);
    entry.has_frozen = true;
  }

  [[nodiscard]] bool SnapshotEntryPending(
      std::size_t entry_index) const noexcept {
    return snapshot_active_ &&
           (snapshot_bits_[entry_index / 64] &
            (std::uint64_t{1} << (entry_index % 64))) != 0;
  }

  [[nodiscard]] std::size_t FindNextSnapshotEntry() const noexcept {
    std::size_t index = snapshot_cursor_;
    while (index < kEntryCapacity) {
      const std::size_t word_index = index / 64;
      const std::size_t bit_offset = index % 64;
      const std::uint64_t bits =
          snapshot_bits_[word_index] & (~std::uint64_t{0} << bit_offset);
      if (bits != 0) {
        return word_index * 64 +
               static_cast<std::size_t>(std::countr_zero(bits));
      }
      index = (word_index + 1) * 64;
    }
    return kEntryCapacity;
  }

  void ReleaseEntry(std::int32_t entry_index) noexcept {
    Entry& entry = entries_[entry_index];
    entry = Entry{};
    entry.next_free = free_head_;
    free_head_ = entry_index;
  }

  static void SetBit(std::vector<std::uint64_t>& bits,
                     std::size_t index) noexcept {
    bits[index / 64] |= std::uint64_t{1} << (index % 64);
  }

  static void ClearBit(std::vector<std::uint64_t>& bits,
                       std::size_t index) noexcept {
    bits[index / 64] &= ~(std::uint64_t{1} << (index % 64));
  }

  std::unique_ptr<Entry[]> entries_{
      std::make_unique<Entry[]>(kEntryCapacity)};
  std::unique_ptr<std::int32_t[]> buckets_{
      std::make_unique<std::int32_t[]>(kBucketCapacity)};
  std::vector<std::uint64_t> active_bits_{
      std::vector<std::uint64_t>(kBitWordCount, 0)};
  std::vector<std::uint64_t> snapshot_bits_{
      std::vector<std::uint64_t>(kBitWordCount, 0)};
  std::int32_t free_head_{-1};
  std::size_t size_{0};
  std::size_t snapshot_cursor_{0};
  std::size_t snapshot_remaining_{0};
  bool snapshot_active_{false};
};

}  // namespace matchcore
