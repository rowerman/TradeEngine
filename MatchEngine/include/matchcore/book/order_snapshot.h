#pragma once

#include "trading_common/types.h"

namespace matchcore {

// 快照位点的一条活跃挂单。
struct OrderSnapshot {
  trading::SeqNum seq_num{0};
  trading::OrderId order_id{0};
  trading::AccountId account_id{0};
  trading::Price price{0};
  trading::Qty leaves_qty{0};
  trading::Side side{trading::Side::kBuy};
};

}  // namespace matchcore
