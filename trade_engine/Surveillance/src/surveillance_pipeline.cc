#include "surveillance/surveillance_pipeline.h"

#include <string>
#include <utility>

namespace surveillance {

SurveillancePipeline::SurveillancePipeline(
    ISurveillanceSink* downstream, SurveillanceConfigSnapshot config,
    AlertDispatcherConfig dispatcher_config)
    : owned_store_(
          std::make_unique<SurveillanceConfigStore>(std::move(config))),
      config_store_(owned_store_.get()),
      detector_sink_(this),
      dispatcher_(downstream, std::move(dispatcher_config)) {
  auto guard = config_store_->Read();
  ConfigureDetectors(*guard);
}

SurveillancePipeline::SurveillancePipeline(
    ISurveillanceSink* downstream, SurveillanceConfigStore* config_store,
    AlertDispatcherConfig dispatcher_config)
    : config_store_(config_store),
      detector_sink_(this),
      dispatcher_(downstream, std::move(dispatcher_config)) {
  if (config_store_ == nullptr) {
    owned_store_ = std::make_unique<SurveillanceConfigStore>();
    config_store_ = owned_store_.get();
  }
  auto guard = config_store_->Read();
  ConfigureDetectors(*guard);
}

void SurveillancePipeline::ConfigureDetectors(
    const SurveillanceConfigSnapshot& snapshot) {
  spoofing_ =
      std::make_unique<SpoofingDetector>(snapshot.spoofing, &detector_sink_);
  wash_trade_ = std::make_unique<WashTradeDetector>(snapshot.wash_trade,
                                                    &detector_sink_);
  layering_ =
      std::make_unique<LayeringDetector>(snapshot.layering, &detector_sink_);
  momentum_ = std::make_unique<MomentumIgnitionDetector>(
      snapshot.momentum_ignition, &detector_sink_);
  cancel_ratio_ = std::make_unique<CancelRatioDetector>(snapshot.cancel_ratio,
                                                        &detector_sink_);
  auction_ = std::make_unique<AuctionDetector>(snapshot.auction,
                                               &detector_sink_);
  applied_config_version_ = snapshot.version;
}

bool SurveillancePipeline::IsEventExempt(
    const SurveillanceEvent& event,
    const SurveillanceConfigSnapshot& snapshot) const noexcept {
  // Only symbol-wide exemptions pre-filter events. Account exemptions are
  // applied to emitted alerts so exempt counterparties (e.g. market makers)
  // still contribute fills, book context and symbol volume for non-exempt
  // participants.
  return event.symbol_id != 0 && snapshot.IsSymbolExempt(event.symbol_id);
}

void SurveillancePipeline::ProcessEvent(const SurveillanceEvent& event) {
  ++processed_events_;

  auto guard = config_store_->Read();
  const SurveillanceConfigSnapshot& snapshot = *guard;
  if (snapshot.version != applied_config_version_) {
    ConfigureDetectors(snapshot);
  }

  struct ActiveConfigRestore {
    const SurveillanceConfigSnapshot** slot;
    const SurveillanceConfigSnapshot* previous;
    ~ActiveConfigRestore() { *slot = previous; }
  } restore{&active_config_, active_config_};
  active_config_ = &snapshot;

  if (event.event_kind == SurveillanceEventKind::kGap) {
    HandleGap(event);
    return;
  }
  if (IsEventExempt(event, snapshot)) {
    return;
  }
  FeedDetectors(event);
}

std::uint64_t SurveillancePipeline::RunSource(
    ISurveillanceEventSource& source) {
  std::uint64_t count = 0;
  SurveillanceEvent event{};
  while (source.TryNext(event)) {
    ProcessEvent(event);
    ++count;
  }
  return count;
}

void SurveillancePipeline::Flush() { dispatcher_.Flush(); }

void SurveillancePipeline::FeedDetectors(const SurveillanceEvent& event) {
  spoofing_->OnEvent(event);
  wash_trade_->OnEvent(event);
  layering_->OnEvent(event);
  momentum_->OnEvent(event);
  cancel_ratio_->OnEvent(event);
  auction_->OnEvent(event);
}

void SurveillancePipeline::HandleGap(const SurveillanceEvent& event) {
  if (event.seq_no == 0 || event.seq_end < event.seq_no) {
    return;
  }

  // Every detector clears tainted rolling/order state on kGap while preserving
  // its monotonic counters, mirroring EventFeedAdapter gap-aware semantics.
  spoofing_->OnEvent(event);
  wash_trade_->OnEvent(event);
  layering_->OnEvent(event);
  momentum_->OnEvent(event);
  cancel_ratio_->OnEvent(event);
  auction_->OnEvent(event);

  ++gap_count_;
  AlertEvent alert{};
  alert.ts_ns = event.event_ts_ns;
  alert.rule = RuleKind::kSurveillanceGap;
  alert.severity = Severity::kHigh;
  alert.account_id = 0;
  alert.counterparty_id = 0;
  alert.symbol_id = 0;
  alert.evidence_seq_start = event.seq_no;
  alert.evidence_seq_end = event.seq_end;
  alert.suppressed_count = 0;
  alert.reserved = 0;
  alert.score = 0.0;
  const std::string summary = "event feed overrun: lost seq [" +
                              std::to_string(event.seq_no) + ", " +
                              std::to_string(event.seq_end) + "]";
  CopySummary(alert, summary);
  EmitAlert(alert);
}

void SurveillancePipeline::DetectorSink::OnAlert(const AlertEvent& alert) {
  owner_->HandleDetectorAlert(alert);
}

void SurveillancePipeline::HandleDetectorAlert(const AlertEvent& alert) {
  if (alert.rule != RuleKind::kSurveillanceGap && active_config_ != nullptr) {
    const SurveillanceConfigSnapshot& config = *active_config_;
    if (!config.IsRuleEnabled(alert.rule)) {
      return;
    }
    if (alert.symbol_id != 0 && config.IsSymbolExempt(alert.symbol_id)) {
      return;
    }
    if (alert.account_id != 0 && config.IsAccountExempt(alert.account_id)) {
      return;
    }
    // Suppress alerts involving an exempt account on either leg; for
    // kWashTrade this covers both sides of the manipulated pair.
    if (alert.counterparty_id != 0 &&
        config.IsAccountExempt(alert.counterparty_id)) {
      return;
    }
  }
  EmitAlert(alert);
}

void SurveillancePipeline::EmitAlert(AlertEvent alert) {
  alert.alert_id = next_alert_id_++;
  ++dispatched_alerts_;
  dispatcher_.OnAlert(alert);
}

}  // namespace surveillance
