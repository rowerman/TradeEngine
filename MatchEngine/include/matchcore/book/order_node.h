#pragma once

#include "trading_common/types.h"

namespace matchcore {

struct PriceLevel;

// 价位内订单节点；对象由 OrderPool 管理，链表只保存非拥有指针。
struct OrderNode {
  trading::OrderId order_id{0};
  trading::AccountId account_id{0};
  trading::Price price{0};
  trading::Qty leaves_qty{0};
  trading::SeqNum seq_num{0};
  trading::Side side{trading::Side::kBuy};
  OrderNode* prev{nullptr};
  OrderNode* next{nullptr};
  PriceLevel* level{nullptr};
};

}  // namespace matchcore
