#pragma once

#include <cstddef>
#include <new>
#include <type_traits>

#include "matchcore/book/order_book.h"
#include "matchcore/book/order_node.h"
#include "te/mem/pmr_resource.h"
#include "te/mem/tcmalloc_lite.h"

namespace matchcore {

// 基于 te::mem 的无异常 OrderNode 分配器，满足 OrderNodeAllocatorPolicy。
// Acquire 失败时返回 nullptr 而非抛出异常，以对齐
// OrderBook::StageCallAuctionOrder / SubmitNewOrder 的空指针拒绝契约。
class TcMallocOrderNodeAllocator {
 public:
  TcMallocOrderNodeAllocator() noexcept = default;

  [[nodiscard]] OrderNode* Acquire() noexcept {
    void* const mem =
        te::mem::AllocateAligned(sizeof(OrderNode), alignof(OrderNode));
    if (mem == nullptr) {
      return nullptr;
    }
    return ::new (mem) OrderNode();
  }

  void Release(OrderNode* ptr) noexcept {
    if (ptr == nullptr) {
      return;
    }
    ptr->~OrderNode();
    te::mem::DeallocateAligned(ptr, sizeof(OrderNode), alignof(OrderNode));
  }
};

static_assert(std::is_nothrow_default_constructible_v<OrderNode>);
static_assert(OrderNodeAllocatorPolicy<TcMallocOrderNodeAllocator>);

// 组合 TcMallocOrderNodeAllocator 与 OrderBook 的便捷别名。
// 使用 PriceLevelLayout::kSparseOrdered 时，可将
// te::mem::GetDefaultTcMallocResource() 或自定义 te::mem::TcMallocResource
// 作为 OrderBook 构造函数的第 3 个参数传入，使价位节点一并由 te::mem 分配。
template <std::size_t OrderCapacity,
          PriceLevelLayout LevelLayout = PriceLevelLayout::kSparseOrdered>
using TcMallocOrderBook =
    OrderBook<OrderCapacity, TcMallocOrderNodeAllocator, LevelLayout>;

}  // namespace matchcore
