#pragma once

#include <cassert>
#include <cstdint>

#include "matchcore/book/order_node.h"

namespace matchcore {

// 同一价格档位的订单 FIFO 队列，只维护链接关系与聚合数量。
struct PriceLevel {
  trading::Price price{0};
  trading::Qty total_qty{0};
  std::uint32_t order_count{0};
  OrderNode* head{nullptr};
  OrderNode* tail{nullptr};

  // 将订单追加到队尾。
  void PushBack(OrderNode* node) noexcept {
    assert(node != nullptr);
    assert(node->level == nullptr);
    assert(node->prev == nullptr && node->next == nullptr);

    node->prev = tail;
    node->next = nullptr;
    node->level = this;
    if (tail != nullptr) {
      tail->next = node;
    } else {
      head = node;
    }
    tail = node;
    total_qty += node->leaves_qty;
    ++order_count;
  }

  // 从队首摘除并返回最早订单；空队列返回 nullptr。
  [[nodiscard]] OrderNode* PopFront() noexcept {
    OrderNode* node = head;
    if (node != nullptr) {
      Remove(node);
    }
    return node;
  }

  // 从任意位置摘除订单并同步聚合数量。
  void Remove(OrderNode* node) noexcept {
    assert(node != nullptr);
    assert(node->level == this);
    assert(order_count > 0);

    if (node->prev != nullptr) {
      node->prev->next = node->next;
    } else {
      head = node->next;
    }
    if (node->next != nullptr) {
      node->next->prev = node->prev;
    } else {
      tail = node->prev;
    }

    total_qty -= node->leaves_qty;
    --order_count;
    node->prev = nullptr;
    node->next = nullptr;
    node->level = nullptr;
  }

  [[nodiscard]] bool Empty() const noexcept { return head == nullptr; }
};

}  // namespace matchcore
