#include <charconv>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <limits>
#include <string>
#include <string_view>
#include <system_error>

#include "surveillance/audit_log.h"
#include "surveillance/config.h"
#include "surveillance/event_log.h"
#include "surveillance/surveillance_pipeline.h"
#include "surveillance/types.h"

#if defined(SURVEILLANCE_ENABLE_EVENT_BUS)
// F3.3 optional event_bus replay hook:
// `event_bus::DeterministicReplayer` only replays SequencedOrderCommand
// (new/cancel order commands) and does not carry counterparty executions,
// cancels/rejects, reference prices or session transitions. Pair it with
// `BookReplayEngine` to reconstruct trade/execution events, synthesize
// canonical SurveillanceEvents and feed them into SurveillancePipeline
// (or record them with EventLogWriter) through the same deterministic path.
// The default SURVEILLANCE_ENABLE_EVENT_BUS=OFF build below stays completely
// independent of event_bus and MatchEngine.
#endif

namespace {

namespace fs = std::filesystem;

using surveillance::AlertDispatcherConfig;
using surveillance::AlertEvent;
using surveillance::AuditLogOptions;
using surveillance::AuditLogWriter;
using surveillance::EventLogReader;
using surveillance::ISurveillanceSink;
using surveillance::RuleKind;
using surveillance::Severity;
using surveillance::SurveillanceConfigSnapshot;
using surveillance::SurveillancePipeline;
using surveillance::VerifyAuditLog;
using surveillance::VerifyResult;
using surveillance::VerifyStatus;

constexpr int kExitOk = 0;
constexpr int kExitIoError = 1;
constexpr int kExitUsageError = 2;
constexpr int kExitVerifyFailed = 3;

struct Options {
  std::string input_path;
  std::string audit_log_path;
  std::string anchor_path;
  bool verify_only{false};
  bool help{false};
  std::uint64_t cooldown_ns{1'000'000'000ULL};
  std::size_t max_cooldown_entries{AlertDispatcherConfig{}.max_cooldown_entries};
};

const char* RuleKindName(RuleKind rule) {
  switch (rule) {
    case RuleKind::kSpoofing:
      return "spoofing";
    case RuleKind::kWashTrade:
      return "wash_trade";
    case RuleKind::kLayering:
      return "layering";
    case RuleKind::kMomentumIgnition:
      return "momentum_ignition";
    case RuleKind::kAbnormalCancelRatio:
      return "abnormal_cancel_ratio";
    case RuleKind::kAuctionManipulation:
      return "auction_manipulation";
    case RuleKind::kSurveillanceGap:
      return "surveillance_gap";
  }
  return "unknown";
}

const char* SeverityName(Severity severity) {
  switch (severity) {
    case Severity::kInfo:
      return "info";
    case Severity::kLow:
      return "low";
    case Severity::kMedium:
      return "medium";
    case Severity::kHigh:
      return "high";
    case Severity::kCritical:
      return "critical";
  }
  return "unknown";
}

const char* VerifyStatusName(VerifyStatus status) {
  switch (status) {
    case VerifyStatus::kOk:
      return "ok";
    case VerifyStatus::kIoError:
      return "io_error";
    case VerifyStatus::kInvalidHeader:
      return "invalid_header";
    case VerifyStatus::kInvalidAnchor:
      return "invalid_anchor";
    case VerifyStatus::kChainBroken:
      return "chain_broken";
    case VerifyStatus::kTruncatedTail:
      return "truncated_tail";
    case VerifyStatus::kTailTruncatedAgainstAnchor:
      return "tail_truncated_against_anchor";
    case VerifyStatus::kAnchorMismatch:
      return "anchor_mismatch";
    case VerifyStatus::kIncompleteRecord:
      return "incomplete_record";
  }
  return "unknown";
}

void PrintUsage(std::FILE* out) {
  std::fprintf(
      out,
      "Usage: te_surveillance_scan --input <event-log> [options]\n"
      "\n"
      "Offline full rescan of a recorded SurveillanceEvent binary log.\n"
      "\n"
      "Options:\n"
      "  --input <path>             Recorded SurveillanceEvent binary log\n"
      "                             (required unless --help or --verify-only).\n"
      "  --audit-log <path>         Write SHA-256 chained AuditLogWriter output\n"
      "                             instead of printing alerts to stdout.\n"
      "  --anchor <path>            Custom anchor checkpoint path for the\n"
      "                             AuditLogWriter / --verify-only check.\n"
      "  --verify-only              Verify an existing --audit-log (and anchor)\n"
      "                             without scanning input; non-zero on failure.\n"
      "  --cooldown-ns <ns>         Default AlertDispatcher cooldown in ns\n"
      "                             (default 1000000000 = 1s; 0 disables).\n"
      "  --max-cooldown-entries <n> AlertDispatcher cooldown table entry cap\n"
      "                             (default 65536; 0 disables suppression).\n"
      "  --help                     Print this usage and exit 0.\n"
      "\n"
      "Exit codes: 0 success, 1 I/O or corrupt input error,\n"
      "            2 bad arguments, 3 audit verification failure.\n");
}

bool ParseU64(std::string_view text, std::uint64_t& out) {
  if (text.empty()) {
    return false;
  }
  const char* begin = text.data();
  const char* end = begin + text.size();
  std::uint64_t value = 0;
  const auto result = std::from_chars(begin, end, value);
  if (result.ec != std::errc() || result.ptr != end) {
    return false;
  }
  out = value;
  return true;
}

bool ParseArgs(int argc, char** argv, Options& options, std::string& error) {
  auto take_value = [&](int& index, std::string_view flag,
                        std::string_view& value) -> bool {
    if (index + 1 >= argc) {
      error = "missing value for " + std::string(flag);
      return false;
    }
    ++index;
    value = argv[index];
    if (value.empty()) {
      error = "empty value for " + std::string(flag);
      return false;
    }
    return true;
  };

  for (int i = 1; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    if (arg == "--input") {
      std::string_view value;
      if (!take_value(i, arg, value)) {
        return false;
      }
      options.input_path = std::string(value);
    } else if (arg == "--audit-log") {
      std::string_view value;
      if (!take_value(i, arg, value)) {
        return false;
      }
      options.audit_log_path = std::string(value);
    } else if (arg == "--anchor") {
      std::string_view value;
      if (!take_value(i, arg, value)) {
        return false;
      }
      options.anchor_path = std::string(value);
    } else if (arg == "--verify-only") {
      options.verify_only = true;
    } else if (arg == "--help" || arg == "-h") {
      options.help = true;
      return true;
    } else if (arg == "--cooldown-ns") {
      std::string_view value;
      if (!take_value(i, arg, value)) {
        return false;
      }
      if (!ParseU64(value, options.cooldown_ns)) {
        error = "invalid --cooldown-ns value: " + std::string(value);
        return false;
      }
    } else if (arg == "--max-cooldown-entries") {
      std::string_view value;
      if (!take_value(i, arg, value)) {
        return false;
      }
      std::uint64_t parsed = 0;
      if (!ParseU64(value, parsed) ||
          parsed > static_cast<std::uint64_t>(
                       std::numeric_limits<std::size_t>::max())) {
        error = "invalid --max-cooldown-entries value: " + std::string(value);
        return false;
      }
      options.max_cooldown_entries = static_cast<std::size_t>(parsed);
    } else {
      error = "unknown argument: " + std::string(arg);
      return false;
    }
  }

  if (options.verify_only) {
    if (options.audit_log_path.empty()) {
      error = "--verify-only requires --audit-log <path>";
      return false;
    }
  } else if (options.input_path.empty()) {
    error = "--input <path> is required";
    return false;
  }
  return true;
}

class StdoutAlertSink final : public ISurveillanceSink {
 public:
  void OnAlert(const AlertEvent& alert) override {
    ++count_;
    std::printf(
        "ALERT id=%llu ts_ns=%llu rule=%s severity=%s account=%llu "
        "counterparty=%llu symbol=%u seq=[%llu,%llu] suppressed=%u "
        "score=%.6f summary=%.*s\n",
        static_cast<unsigned long long>(alert.alert_id),
        static_cast<unsigned long long>(alert.ts_ns), RuleKindName(alert.rule),
        SeverityName(alert.severity),
        static_cast<unsigned long long>(alert.account_id),
        static_cast<unsigned long long>(alert.counterparty_id),
        static_cast<unsigned>(alert.symbol_id),
        static_cast<unsigned long long>(alert.evidence_seq_start),
        static_cast<unsigned long long>(alert.evidence_seq_end),
        static_cast<unsigned>(alert.suppressed_count), alert.score,
        static_cast<int>(sizeof(alert.summary)), alert.summary);
  }

  [[nodiscard]] std::uint64_t count() const noexcept { return count_; }

 private:
  std::uint64_t count_{0};
};

int RunVerifyOnly(const Options& options) {
  const fs::path log_path(options.audit_log_path);
  const fs::path anchor_path =
      options.anchor_path.empty() ? fs::path{} : fs::path(options.anchor_path);
  const VerifyResult result = VerifyAuditLog(log_path, anchor_path, true);
  if (result.status != VerifyStatus::kOk) {
    std::fprintf(
        stderr,
        "audit verification FAILED: status=%s records=%llu first_bad_seq=%llu "
        "message=%s\n",
        VerifyStatusName(result.status),
        static_cast<unsigned long long>(result.record_count),
        static_cast<unsigned long long>(result.first_bad_seq),
        result.message.c_str());
    return kExitVerifyFailed;
  }
  std::printf("audit verification OK: records=%llu%s%s\n",
              static_cast<unsigned long long>(result.record_count),
              result.message.empty() ? "" : " message=",
              result.message.empty() ? "" : result.message.c_str());
  return kExitOk;
}

int RunScan(const Options& options) {
  EventLogReader reader;
  std::string error;
  if (!reader.Open(options.input_path, &error)) {
    std::fprintf(stderr, "error: cannot open input event log '%s': %s\n",
                 options.input_path.c_str(), error.c_str());
    return kExitIoError;
  }

  AlertDispatcherConfig dispatcher_config{};
  dispatcher_config.default_cooldown_ns = options.cooldown_ns;
  dispatcher_config.max_cooldown_entries = options.max_cooldown_entries;
  const SurveillanceConfigSnapshot config{};

  if (!options.audit_log_path.empty()) {
    AuditLogOptions audit_options{};
    audit_options.anchor_path = options.anchor_path;
    AuditLogWriter audit_writer(audit_options);
    if (!audit_writer.Open(options.audit_log_path, &error)) {
      std::fprintf(stderr, "error: cannot open audit log '%s': %s\n",
                   options.audit_log_path.c_str(), error.c_str());
      (void)reader.Close();
      return kExitIoError;
    }

    SurveillancePipeline pipeline(&audit_writer, config, dispatcher_config);
    const std::uint64_t processed = pipeline.RunSource(reader);
    const bool input_error = reader.had_error();
    pipeline.Flush();
    std::string close_error;
    const bool closed = audit_writer.Close(&close_error);
    const std::string audit_error = audit_writer.last_error();
    const std::uint64_t audit_records = audit_writer.record_count();
    const fs::path anchor_path = audit_writer.anchor_path();
    (void)reader.Close();

    int exit_code = kExitOk;
    if (input_error) {
      std::fprintf(stderr,
                   "error: corrupt or truncated input event log after %llu "
                   "events: %s\n",
                   static_cast<unsigned long long>(processed),
                   reader.error().c_str());
      exit_code = kExitIoError;
    }
    if (!closed || !audit_error.empty()) {
      std::fprintf(stderr, "error: audit log write failed: %s\n",
                   (!closed ? close_error : audit_error).c_str());
      exit_code = kExitIoError;
    }
    if (exit_code == kExitOk) {
      std::printf(
          "surveillance scan complete: events=%llu candidates=%llu gaps=%llu "
          "audit_records=%llu audit_log=%s anchor=%s\n",
          static_cast<unsigned long long>(processed),
          static_cast<unsigned long long>(pipeline.dispatched_alerts()),
          static_cast<unsigned long long>(pipeline.gap_count()),
          static_cast<unsigned long long>(audit_records),
          options.audit_log_path.c_str(), anchor_path.string().c_str());
    }
    return exit_code;
  }

  StdoutAlertSink stdout_sink;
  SurveillancePipeline pipeline(&stdout_sink, config, dispatcher_config);
  const std::uint64_t processed = pipeline.RunSource(reader);
  const bool input_error = reader.had_error();
  pipeline.Flush();
  (void)reader.Close();

  if (input_error) {
    std::fprintf(stderr,
                 "error: corrupt or truncated input event log after %llu "
                 "events: %s\n",
                 static_cast<unsigned long long>(processed),
                 reader.error().c_str());
    return kExitIoError;
  }
  std::printf(
      "surveillance scan complete: events=%llu alerts=%llu candidates=%llu "
      "gaps=%llu\n",
      static_cast<unsigned long long>(processed),
      static_cast<unsigned long long>(stdout_sink.count()),
      static_cast<unsigned long long>(pipeline.dispatched_alerts()),
      static_cast<unsigned long long>(pipeline.gap_count()));
  if (std::fflush(stdout) != 0 || std::ferror(stdout) != 0) {
    std::fprintf(stderr, "error: failed to write scan output to stdout\n");
    return kExitIoError;
  }
  return kExitOk;
}

}  // namespace

int main(int argc, char** argv) {
  Options options;
  std::string parse_error;
  if (!ParseArgs(argc, argv, options, parse_error)) {
    std::fprintf(stderr, "error: %s\n", parse_error.c_str());
    PrintUsage(stderr);
    return kExitUsageError;
  }
  if (options.help) {
    PrintUsage(stdout);
    return kExitOk;
  }

  if (options.verify_only) {
    return RunVerifyOnly(options);
  }
  return RunScan(options);
}
