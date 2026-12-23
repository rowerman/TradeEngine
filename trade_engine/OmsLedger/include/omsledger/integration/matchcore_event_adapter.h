#pragma once

#include "matchcore/engine/egress_router.h"
#include "omsledger/coro/report_dispatcher.h"

namespace oms {

// 将 Egress 回报复制并投递到 ReportDispatcher 的有界入口队列。
class MatchCoreEventAdapter final : public matchcore::MatchEventSink {
 public:
  explicit MatchCoreEventAdapter(ReportDispatcher& dispatcher)
      : dispatcher_(dispatcher) {}

  void PublishMatchEvent(const trading::MatchEvent& event) override;

 private:
  ReportDispatcher& dispatcher_;
};

}  // namespace oms
