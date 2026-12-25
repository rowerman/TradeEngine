#pragma once

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <utility>

#include "matchcore/book/price_level.h"
#include "trading_common/types.h"

namespace matchcore {

// 连续存储的稳定档位槽位；有序索引只保存槽位编号，移动档位时不会使订单指针失效。
template <std::size_t Capacity,
          typename Compare = std::greater<trading::Price>>
  requires(Capacity > 0)
class PriceLevelTable {
 public:
  PriceLevelTable()
      : slots_(std::make_unique<Slot[]>(Capacity)),
        ordered_(std::make_unique<std::uint32_t[]>(Capacity)),
        free_slots_(std::make_unique<std::uint32_t[]>(Capacity)) {
    for (std::size_t index = 0; index < Capacity; ++index) {
      free_slots_[index] = static_cast<std::uint32_t>(Capacity - 1 - index);
    }
  }

  PriceLevelTable(const PriceLevelTable&) = delete;
  PriceLevelTable& operator=(const PriceLevelTable&) = delete;
  PriceLevelTable(PriceLevelTable&&) = delete;
  PriceLevelTable& operator=(PriceLevelTable&&) = delete;

  [[nodiscard]] bool empty() const noexcept { return size_ == 0; }

  [[nodiscard]] std::size_t size() const noexcept { return size_; }

  // 查找指定价格档位，不存在时返回空。
  [[nodiscard]] PriceLevel* Find(trading::Price price) noexcept {
    const std::size_t position = LowerBound(price);
    if (position == size_ ||
        slots_[ordered_[position]].level.price != price) {
      return nullptr;
    }
    return &slots_[ordered_[position]].level;
  }

  [[nodiscard]] const PriceLevel* Find(
      trading::Price price) const noexcept {
    const std::size_t position = LowerBound(price);
    if (position == size_ ||
        slots_[ordered_[position]].level.price != price) {
      return nullptr;
    }
    return &slots_[ordered_[position]].level;
  }

  // 准备一个档位；价格不存在时占用空闲槽位并按价格顺序插入索引。
  [[nodiscard]] PriceLevel* TryInsert(trading::Price price) noexcept {
    const std::size_t position = LowerBound(price);
    if (position < size_ &&
        slots_[ordered_[position]].level.price == price) {
      return &slots_[ordered_[position]].level;
    }
    if (size_ == Capacity) {
      return nullptr;
    }

    const std::uint32_t slot_index = free_slots_[--free_size_];
    Slot& slot = slots_[slot_index];
    slot.level = PriceLevel{.price = price};
    for (std::size_t index = size_; index > position; --index) {
      ordered_[index] = ordered_[index - 1];
    }
    ordered_[position] = slot_index;
    ++size_;
    return &slot.level;
  }

  // 档位变空后按价格删除其稳定槽位。
  bool Erase(trading::Price price) noexcept {
    const std::size_t position = LowerBound(price);
    if (position == size_ ||
        slots_[ordered_[position]].level.price != price) {
      return false;
    }

    const std::uint32_t slot_index = ordered_[position];
    for (std::size_t index = position + 1; index < size_; ++index) {
      ordered_[index - 1] = ordered_[index];
    }
    --size_;
    Slot& slot = slots_[slot_index];
    slot.level = PriceLevel{};
    free_slots_[free_size_++] = slot_index;
    return true;
  }

  // 清空全部档位并归还稳定槽位，幂等且不释放底层容量。
  void Clear() noexcept {
    for (std::size_t index = 0; index < size_; ++index) {
      const std::uint32_t slot_index = ordered_[index];
      slots_[slot_index].level = PriceLevel{};
      free_slots_[free_size_++] = slot_index;
    }
    size_ = 0;
  }

  // 返回最优先档位；调用方需先确认表非空。
  [[nodiscard]] PriceLevel& Best() noexcept {
    assert(size_ > 0);
    return slots_[ordered_[0]].level;
  }

  [[nodiscard]] const PriceLevel& Best() const noexcept {
    assert(size_ > 0);
    return slots_[ordered_[0]].level;
  }

  template <typename Visitor>
  void ForEach(Visitor&& visitor) const {
    for (std::size_t index = 0; index < size_; ++index) {
      const Slot& slot = slots_[ordered_[index]];
      visitor(slot.level.price, slot.level);
    }
  }

  template <typename Visitor>
  void ForEachUntil(Visitor&& visitor) const {
    for (std::size_t index = 0; index < size_; ++index) {
      const Slot& slot = slots_[ordered_[index]];
      if (!visitor(slot.level.price, slot.level)) {
        return;
      }
    }
  }

 private:
  struct Slot {
    PriceLevel level{};
  };

  [[nodiscard]] std::size_t LowerBound(trading::Price price) const noexcept {
    std::size_t low = 0;
    std::size_t high = size_;
    while (low < high) {
      const std::size_t middle = low + (high - low) / 2;
      const trading::Price candidate =
          slots_[ordered_[middle]].level.price;
      if (Compare{}(candidate, price)) {
        low = middle + 1;
      } else {
        high = middle;
      }
    }
    return low;
  }

  std::unique_ptr<Slot[]> slots_;
  std::unique_ptr<std::uint32_t[]> ordered_;
  std::unique_ptr<std::uint32_t[]> free_slots_;
  std::size_t size_{0};
  std::size_t free_size_{Capacity};
};

}  // namespace matchcore
