#include "omsledger/integration/matchcore_event_adapter.h"

namespace oms {

void MatchCoreEventAdapter::PublishMatchEvent(
    const trading::MatchEvent& event) {
  // Enqueue 按值接收，返回前完成复制并可能在队列满时反压 Egress。
  dispatcher_.Enqueue(event);
}

}  // namespace oms
