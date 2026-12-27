#pragma once

#include <cstdint>
#include <memory>

#include "surveillance/alert_dispatcher.h"
#include "surveillance/config.h"
#include "surveillance/event_adapter.h"
#include "surveillance/types.h"

namespace surveillance {

// Deterministic full surveillance pipeline wiring the hot-reloadable config
// store, all six detectors, gap accounting and AlertDispatcher. Alert ids are
// assigned monotonically starting at 1 immediately before dispatcher
// admission, so identical event streams produce identical alert sequences.
// Not thread-safe: single-threaded or externally synchronized.
class SurveillancePipeline {
 public:
  explicit SurveillancePipeline(
      ISurveillanceSink* downstream,
      SurveillanceConfigSnapshot config = {},
      AlertDispatcherConfig dispatcher_config = {});
  explicit SurveillancePipeline(
      ISurveillanceSink* downstream,
      SurveillanceConfigStore* config_store,
      AlertDispatcherConfig dispatcher_config = {});

  SurveillancePipeline(const SurveillancePipeline&) = delete;
  SurveillancePipeline& operator=(const SurveillancePipeline&) = delete;

  // Feeds one canonical event through config snapshot filtering, detectors,
  // gap handling and alert dispatch.
  void ProcessEvent(const SurveillanceEvent& event);

  // Drains a read-only source until TryNext returns false (EOF or error).
  // Returns the number of processed events; callers check source state for
  // error reporting.
  std::uint64_t RunSource(ISurveillanceEventSource& source);

  // Emits pending cooldown suppressed_count summaries downstream.
  void Flush();

  [[nodiscard]] SurveillanceConfigStore& config_store() noexcept {
    return *config_store_;
  }
  [[nodiscard]] const SurveillanceConfigStore& config_store() const noexcept {
    return *config_store_;
  }
  [[nodiscard]] AlertDispatcher& dispatcher() noexcept { return dispatcher_; }
  [[nodiscard]] const AlertDispatcher& dispatcher() const noexcept {
    return dispatcher_;
  }

  [[nodiscard]] std::uint64_t processed_events() const noexcept {
    return processed_events_;
  }
  // Number of alert candidates admitted to AlertDispatcher (including ones
  // later suppressed into cooldown summaries).
  [[nodiscard]] std::uint64_t dispatched_alerts() const noexcept {
    return dispatched_alerts_;
  }
  [[nodiscard]] std::uint64_t gap_count() const noexcept { return gap_count_; }
  [[nodiscard]] std::uint64_t next_alert_id() const noexcept {
    return next_alert_id_;
  }

 private:
  class DetectorSink final : public ISurveillanceSink {
   public:
    explicit DetectorSink(SurveillancePipeline* owner) noexcept
        : owner_(owner) {}
    void OnAlert(const AlertEvent& alert) override;

   private:
    SurveillancePipeline* owner_;
  };

  void ConfigureDetectors(const SurveillanceConfigSnapshot& snapshot);
  bool IsEventExempt(const SurveillanceEvent& event,
                     const SurveillanceConfigSnapshot& snapshot) const noexcept;
  void FeedDetectors(const SurveillanceEvent& event);
  void HandleGap(const SurveillanceEvent& event);
  void HandleDetectorAlert(const AlertEvent& alert);
  void EmitAlert(AlertEvent alert);

  std::unique_ptr<SurveillanceConfigStore> owned_store_;
  SurveillanceConfigStore* config_store_{nullptr};
  DetectorSink detector_sink_;
  AlertDispatcher dispatcher_;

  std::unique_ptr<SpoofingDetector> spoofing_;
  std::unique_ptr<WashTradeDetector> wash_trade_;
  std::unique_ptr<LayeringDetector> layering_;
  std::unique_ptr<MomentumIgnitionDetector> momentum_;
  std::unique_ptr<CancelRatioDetector> cancel_ratio_;
  std::unique_ptr<AuctionDetector> auction_;

  const SurveillanceConfigSnapshot* active_config_{nullptr};
  std::uint64_t applied_config_version_{0};
  std::uint64_t next_alert_id_{1};
  std::uint64_t processed_events_{0};
  std::uint64_t dispatched_alerts_{0};
  std::uint64_t gap_count_{0};
};

}  // namespace surveillance
