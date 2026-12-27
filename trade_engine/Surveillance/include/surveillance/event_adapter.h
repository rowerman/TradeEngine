#pragma once

#include "surveillance/types.h"

namespace surveillance {

// Consumer of emitted surveillance alerts. Implemented by the dispatcher,
// audit writer, and test doubles; must be non-blocking on the hot path.
class ISurveillanceSink {
 public:
  virtual ~ISurveillanceSink() = default;

  virtual void OnAlert(const AlertEvent& alert) = 0;
};

// Lightweight read-only source of normalized surveillance events.
// Implementations (e.g. RecordedLogSource, EventFeedAdapter) populate `out`
// with the next available event and return true, or return false if no event
// is currently available. Sequence gaps are surfaced as events with
// event_kind == SurveillanceEventKind::kGap and account_id == 0.
class ISurveillanceEventSource {
 public:
  virtual ~ISurveillanceEventSource() = default;

  virtual bool TryNext(SurveillanceEvent& out) = 0;
};

}  // namespace surveillance
