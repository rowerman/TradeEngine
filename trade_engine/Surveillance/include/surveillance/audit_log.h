#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "surveillance/event_adapter.h"
#include "surveillance/sha256.h"
#include "surveillance/types.h"

namespace surveillance {

// On-disk canonical binary layout constants (all multi-byte fields are
// little-endian). See audit_log.cc for the explicit field serialization.
namespace audit_format {

inline constexpr std::array<std::uint8_t, 8> kLogFileMagic{
    'S', 'V', 'L', 'O', 'G', '0', '0', '1'};
inline constexpr std::uint32_t kLogFileVersion = 1;
inline constexpr std::uint32_t kRecordMagic = 0x534C4F47u;
inline constexpr std::array<std::uint8_t, 8> kAnchorMagic{
    'S', 'V', 'A', 'N', 'C', '0', '0', '1'};
inline constexpr std::uint32_t kAnchorVersion = 1;

inline constexpr std::size_t kSummarySize = 128;
inline constexpr std::size_t kLogHeaderSize = 48;
inline constexpr std::size_t kPayloadSize = 198;
inline constexpr std::size_t kRecordSize = 274;
inline constexpr std::size_t kAnchorSize = 88;

static_assert(sizeof(AlertEvent::summary) == kSummarySize);

}  // namespace audit_format

struct AuditLogOptions {
  // When true, every Append() fsyncs the log and atomically rewrites the
  // anchor before returning. When false, the log record is written
  // immediately but fsync + anchor update happen only on Sync()/Close().
  bool sync_every_record{true};
  // Allows opening a non-empty log whose anchor file is missing. Default is
  // false because a missing anchor cannot prove the tail was not truncated.
  bool allow_missing_anchor{false};
  // Empty means derive "<log_path>.anchor".
  std::filesystem::path anchor_path{};
};

enum class VerifyStatus {
  kOk,
  kIoError,
  kInvalidHeader,
  kInvalidAnchor,
  kChainBroken,
  kTruncatedTail,
  kTailTruncatedAgainstAnchor,
  kAnchorMismatch,
  kIncompleteRecord,
};

struct VerifyResult {
  VerifyStatus status{VerifyStatus::kOk};
  std::uint64_t record_count{0};
  std::uint64_t first_bad_seq{0};
  sha256::Digest last_digest{};
  std::string message;
};

// Default anchor path: "<log_path>.anchor".
std::filesystem::path DefaultAnchorPath(const std::filesystem::path& log_path);

// Verifies the log header, hash chain, absence of trailing partial bytes and
// (when require_anchor is true) consistency with the independent anchor:
//   * missing/corrupt anchor                    -> kInvalidAnchor
//   * log record count < anchor.record_count    -> kTailTruncatedAgainstAnchor
//   * same count but different last digest       -> kAnchorMismatch
//   * log ahead of anchor: the anchor checkpoint record's digest must match
//     anchor.last_digest, otherwise -> kAnchorMismatch. If it matches the log
//     is legitimately ahead (crash between log write and anchor update) and
//     the result is kOk with a diagnostic message.
// Note: deleting the last log record reduces the count below the anchor, so
// it always fails verification.
VerifyResult VerifyAuditLog(const std::filesystem::path& log_path,
                            const std::filesystem::path& anchor_path = {},
                            bool require_anchor = true);

// Verifies the log and decodes every record into `out`. On any non-kOk
// status `out` is cleared.
VerifyResult ReadAuditLog(const std::filesystem::path& log_path,
                          std::vector<AlertEvent>& out,
                          const std::filesystem::path& anchor_path = {},
                          bool require_anchor = true);

// Append-only, hash-chained audit log writer with an independent atomic
// checkpoint anchor for tail-truncation / tail-forgery detection.
// Not thread-safe: single-threaded or externally synchronized.
class AuditLogWriter : public ISurveillanceSink {
 public:
  explicit AuditLogWriter(AuditLogOptions options = {});
  ~AuditLogWriter() override;

  AuditLogWriter(const AuditLogWriter&) = delete;
  AuditLogWriter& operator=(const AuditLogWriter&) = delete;

  // Opens (or recovers) the log. Returns false and sets `*error` (when
  // non-null) on any header/anchor/chain tamper or I/O failure. On recovery
  // it may truncate only an incomplete trailing record; it refuses to
  // overwrite when the log lags the anchor or the chain is broken.
  bool Open(const std::filesystem::path& log_path, std::string* error = nullptr);

  // Appends one canonical record. Returns false on error (see last_error()).
  bool Append(const AlertEvent& alert);

  // ISurveillanceSink: delegates to Append(); failures are recorded in
  // last_error().
  void OnAlert(const AlertEvent& alert) override;

  // fsyncs the log and atomically persists the current anchor checkpoint.
  bool Sync(std::string* error = nullptr);

  // Atomically persists the current in-memory checkpoint to the anchor file
  // (does not fsync the log).
  bool UpdateAnchor(std::string* error = nullptr);

  // fsyncs the log, updates the anchor and closes the handle. Idempotent.
  bool Close(std::string* error = nullptr);

  [[nodiscard]] bool is_open() const noexcept { return fd_ >= 0; }
  [[nodiscard]] std::uint64_t record_count() const noexcept {
    return record_count_;
  }
  [[nodiscard]] const sha256::Digest& last_digest() const noexcept {
    return last_digest_;
  }
  [[nodiscard]] const std::filesystem::path& log_path() const noexcept {
    return log_path_;
  }
  [[nodiscard]] const std::filesystem::path& anchor_path() const noexcept {
    return anchor_path_;
  }
  [[nodiscard]] const std::string& last_error() const noexcept {
    return last_error_;
  }

 private:
  bool Fail(std::string message, std::string* error);

  AuditLogOptions options_;
  std::filesystem::path log_path_;
  std::filesystem::path anchor_path_;
  int fd_{-1};
  std::uint64_t record_count_{0};
  sha256::Digest genesis_digest_{};
  sha256::Digest last_digest_{};
  std::uint64_t next_offset_{0};
  std::string last_error_;
};

}  // namespace surveillance
