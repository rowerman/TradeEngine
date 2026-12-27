#include "surveillance/audit_log.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace surveillance {

namespace {

namespace fs = std::filesystem;
using audit_format::kAnchorMagic;
using audit_format::kAnchorSize;
using audit_format::kAnchorVersion;
using audit_format::kLogFileMagic;
using audit_format::kLogFileVersion;
using audit_format::kLogHeaderSize;
using audit_format::kPayloadSize;
using audit_format::kRecordMagic;
using audit_format::kRecordSize;
using audit_format::kSummarySize;
using sha256::Digest;

constexpr std::size_t kRecordPrevOffset = 4 + 8;
constexpr std::size_t kRecordPayloadOffset = 4 + 8 + 32;
constexpr std::size_t kRecordDigestOffset = kRecordPayloadOffset + kPayloadSize;
constexpr std::size_t kRecordDigestInputSize =
    kRecordSize - 4 - static_cast<std::size_t>(32);

static_assert(kRecordDigestInputSize == 8 + 32 + kPayloadSize);
static_assert(kRecordDigestOffset + 32 == kRecordSize);

void StoreU32LE(std::uint8_t* out, std::uint32_t value) noexcept {
  out[0] = static_cast<std::uint8_t>(value & 0xFFu);
  out[1] = static_cast<std::uint8_t>((value >> 8) & 0xFFu);
  out[2] = static_cast<std::uint8_t>((value >> 16) & 0xFFu);
  out[3] = static_cast<std::uint8_t>((value >> 24) & 0xFFu);
}

void StoreU64LE(std::uint8_t* out, std::uint64_t value) noexcept {
  for (std::size_t i = 0; i < 8; ++i) {
    out[i] = static_cast<std::uint8_t>((value >> (8 * i)) & 0xFFu);
  }
}

std::uint32_t LoadU32LE(const std::uint8_t* data) noexcept {
  return static_cast<std::uint32_t>(data[0]) |
         (static_cast<std::uint32_t>(data[1]) << 8) |
         (static_cast<std::uint32_t>(data[2]) << 16) |
         (static_cast<std::uint32_t>(data[3]) << 24);
}

std::uint64_t LoadU64LE(const std::uint8_t* data) noexcept {
  std::uint64_t value = 0;
  for (std::size_t i = 0; i < 8; ++i) {
    value |= static_cast<std::uint64_t>(data[i]) << (8 * i);
  }
  return value;
}

void PutU8(std::vector<std::uint8_t>& out, std::uint8_t value) {
  out.push_back(value);
}

void PutU32(std::vector<std::uint8_t>& out, std::uint32_t value) {
  std::uint8_t bytes[4];
  StoreU32LE(bytes, value);
  out.insert(out.end(), bytes, bytes + 4);
}

void PutU64(std::vector<std::uint8_t>& out, std::uint64_t value) {
  std::uint8_t bytes[8];
  StoreU64LE(bytes, value);
  out.insert(out.end(), bytes, bytes + 8);
}

void PutDigest(std::vector<std::uint8_t>& out, const Digest& digest) {
  out.insert(out.end(), digest.begin(), digest.end());
}

Digest ComputeGenesisDigest() {
  std::array<std::uint8_t, 16> prefix{};
  std::memcpy(prefix.data(), kLogFileMagic.data(), kLogFileMagic.size());
  StoreU32LE(prefix.data() + 8, kLogFileVersion);
  StoreU32LE(prefix.data() + 12, 0);
  return sha256::Sha256Digest(prefix.data(), prefix.size());
}

std::vector<std::uint8_t> EncodeHeader(const Digest& genesis) {
  std::vector<std::uint8_t> out;
  out.reserve(kLogHeaderSize);
  out.insert(out.end(), kLogFileMagic.begin(), kLogFileMagic.end());
  PutU32(out, kLogFileVersion);
  PutU32(out, 0);
  PutDigest(out, genesis);
  return out;
}

std::vector<std::uint8_t> EncodePayload(const AlertEvent& alert) {
  std::vector<std::uint8_t> out;
  out.reserve(kPayloadSize);
  PutU64(out, alert.alert_id);
  PutU64(out, alert.ts_ns);
  PutU8(out, static_cast<std::uint8_t>(alert.rule));
  PutU8(out, static_cast<std::uint8_t>(alert.severity));
  PutU64(out, alert.account_id);
  PutU64(out, alert.counterparty_id);
  PutU32(out, alert.symbol_id);
  PutU64(out, alert.evidence_seq_start);
  PutU64(out, alert.evidence_seq_end);
  PutU32(out, alert.suppressed_count);
  PutU32(out, alert.reserved);
  PutU64(out, std::bit_cast<std::uint64_t>(alert.score));
  const auto* summary = reinterpret_cast<const std::uint8_t*>(alert.summary);
  out.insert(out.end(), summary, summary + kSummarySize);
  return out;
}

AlertEvent DecodePayload(const std::uint8_t* data) {
  AlertEvent alert{};
  const std::uint8_t* p = data;
  alert.alert_id = LoadU64LE(p);
  p += 8;
  alert.ts_ns = LoadU64LE(p);
  p += 8;
  alert.rule = static_cast<RuleKind>(*p++);
  alert.severity = static_cast<Severity>(*p++);
  alert.account_id = LoadU64LE(p);
  p += 8;
  alert.counterparty_id = LoadU64LE(p);
  p += 8;
  alert.symbol_id = LoadU32LE(p);
  p += 4;
  alert.evidence_seq_start = LoadU64LE(p);
  p += 8;
  alert.evidence_seq_end = LoadU64LE(p);
  p += 8;
  alert.suppressed_count = LoadU32LE(p);
  p += 4;
  alert.reserved = LoadU32LE(p);
  p += 4;
  alert.score = std::bit_cast<double>(LoadU64LE(p));
  p += 8;
  std::memcpy(alert.summary, p, kSummarySize);
  return alert;
}

std::vector<std::uint8_t> BuildRecord(std::uint64_t seq, const Digest& prev,
                                      const std::vector<std::uint8_t>& payload,
                                      Digest& out_digest) {
  std::vector<std::uint8_t> record;
  record.reserve(kRecordSize);
  PutU32(record, kRecordMagic);
  PutU64(record, seq);
  PutDigest(record, prev);
  record.insert(record.end(), payload.begin(), payload.end());
  out_digest = sha256::Sha256Digest(record.data() + 4, kRecordDigestInputSize);
  PutDigest(record, out_digest);
  return record;
}

std::vector<std::uint8_t> EncodeAnchor(std::uint64_t record_count,
                                       const Digest& last_digest) {
  std::vector<std::uint8_t> out;
  out.reserve(kAnchorSize);
  out.insert(out.end(), kAnchorMagic.begin(), kAnchorMagic.end());
  PutU32(out, kAnchorVersion);
  PutU32(out, 0);
  PutU64(out, record_count);
  PutDigest(out, last_digest);
  const Digest anchor_digest = sha256::Sha256Digest(out.data(), out.size());
  PutDigest(out, anchor_digest);
  return out;
}

bool ReadAllAt(int fd, std::uint64_t offset, void* buffer,
               std::size_t size) noexcept {
  auto* dst = static_cast<std::uint8_t*>(buffer);
  std::size_t done = 0;
  while (done < size) {
    const ssize_t n =
        ::pread(fd, dst + done, size - done,
                static_cast<off_t>(offset + static_cast<std::uint64_t>(done)));
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      return false;
    }
    if (n == 0) {
      errno = EIO;
      return false;
    }
    done += static_cast<std::size_t>(n);
  }
  return true;
}

bool WriteAllAt(int fd, std::uint64_t offset, const void* buffer,
                std::size_t size) noexcept {
  const auto* src = static_cast<const std::uint8_t*>(buffer);
  std::size_t done = 0;
  while (done < size) {
    const ssize_t n =
        ::pwrite(fd, src + done, size - done,
                 static_cast<off_t>(offset + static_cast<std::uint64_t>(done)));
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      return false;
    }
    if (n == 0) {
      errno = EIO;
      return false;
    }
    done += static_cast<std::size_t>(n);
  }
  return true;
}

bool WriteAll(int fd, const void* buffer, std::size_t size) noexcept {
  const auto* src = static_cast<const std::uint8_t*>(buffer);
  std::size_t done = 0;
  while (done < size) {
    const ssize_t n = ::write(fd, src + done, size - done);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      return false;
    }
    if (n == 0) {
      errno = EIO;
      return false;
    }
    done += static_cast<std::size_t>(n);
  }
  return true;
}

bool FsyncFd(int fd) noexcept {
  while (::fsync(fd) != 0) {
    if (errno == EINTR) {
      continue;
    }
    return false;
  }
  return true;
}

bool FtruncateFd(int fd, off_t length) noexcept {
  while (::ftruncate(fd, length) != 0) {
    if (errno == EINTR) {
      continue;
    }
    return false;
  }
  return true;
}

struct AnchorData {
  std::uint64_t record_count{0};
  Digest last_digest{};
};

bool ReadAnchorFile(const fs::path& path, AnchorData& out, std::string& error) {
  const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    error = "cannot open anchor file: " + std::string(std::strerror(errno));
    return false;
  }
  struct stat st {};
  if (::fstat(fd, &st) != 0) {
    const int saved_errno = errno;
    ::close(fd);
    error = "cannot stat anchor file: " + std::string(std::strerror(saved_errno));
    return false;
  }
  if (!S_ISREG(st.st_mode)) {
    ::close(fd);
    error = "anchor file is not a regular file";
    return false;
  }
  if (st.st_size != static_cast<off_t>(kAnchorSize)) {
    ::close(fd);
    error = "invalid anchor file size";
    return false;
  }
  std::array<std::uint8_t, kAnchorSize> data{};
  if (!ReadAllAt(fd, 0, data.data(), data.size())) {
    const int saved_errno = errno;
    ::close(fd);
    error = "failed to read anchor file: " + std::string(std::strerror(saved_errno));
    return false;
  }
  ::close(fd);

  if (!std::equal(kAnchorMagic.begin(), kAnchorMagic.end(), data.begin())) {
    error = "invalid anchor magic";
    return false;
  }
  if (LoadU32LE(data.data() + 8) != kAnchorVersion ||
      LoadU32LE(data.data() + 12) != 0) {
    error = "unsupported anchor header";
    return false;
  }
  Digest stored_digest{};
  std::memcpy(stored_digest.data(), data.data() + 56, 32);
  const Digest computed_digest = sha256::Sha256Digest(data.data(), 56);
  if (stored_digest != computed_digest) {
    error = "anchor digest mismatch";
    return false;
  }
  out.record_count = LoadU64LE(data.data() + 16);
  std::memcpy(out.last_digest.data(), data.data() + 24, 32);
  return true;
}

bool WriteAnchorFile(const fs::path& anchor_path, std::uint64_t record_count,
                     const Digest& last_digest, std::string* error) {
  const std::vector<std::uint8_t> data =
      EncodeAnchor(record_count, last_digest);
  static std::atomic<std::uint64_t> temp_counter{0};
  const std::uint64_t suffix =
      temp_counter.fetch_add(1, std::memory_order_relaxed);
  const fs::path temp_path(
      anchor_path.string() + ".tmp." +
      std::to_string(static_cast<long long>(::getpid())) + "." +
      std::to_string(suffix));
  const int fd = ::open(temp_path.c_str(),
                        O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
  if (fd < 0) {
    if (error != nullptr) {
      *error =
          "cannot create anchor temp file: " + std::string(std::strerror(errno));
    }
    return false;
  }
  bool ok = WriteAll(fd, data.data(), data.size());
  int saved_errno = ok ? 0 : errno;
  if (ok && !FsyncFd(fd)) {
    saved_errno = errno;
    ok = false;
  }
  if (::close(fd) != 0 && ok) {
    saved_errno = errno;
    ok = false;
  }
  if (!ok) {
    ::unlink(temp_path.c_str());
    if (error != nullptr) {
      *error = "failed to write anchor temp file: " +
               std::string(std::strerror(saved_errno));
    }
    return false;
  }
  if (::rename(temp_path.c_str(), anchor_path.c_str()) != 0) {
    saved_errno = errno;
    ::unlink(temp_path.c_str());
    if (error != nullptr) {
      *error = "failed to rename anchor temp file: " +
               std::string(std::strerror(saved_errno));
    }
    return false;
  }
  fs::path parent_dir = anchor_path.parent_path();
  if (parent_dir.empty()) {
    parent_dir = ".";
  }
  const int dir_fd = ::open(parent_dir.c_str(),
                            O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (dir_fd >= 0) {
    (void)FsyncFd(dir_fd);
    ::close(dir_fd);
  }
  return true;
}

bool ValidateRecordBytes(const std::uint8_t* bytes, std::uint64_t expected_seq,
                         const Digest& expected_prev,
                         Digest& out_stored_digest, std::string& message) {
  if (LoadU32LE(bytes) != kRecordMagic) {
    message = "invalid record magic at record " +
              std::to_string(expected_seq);
    return false;
  }
  const std::uint64_t seq = LoadU64LE(bytes + 4);
  if (seq != expected_seq) {
    message = "record sequence discontinuity: expected " +
              std::to_string(expected_seq) + ", got " + std::to_string(seq);
    return false;
  }
  Digest prev{};
  std::memcpy(prev.data(), bytes + kRecordPrevOffset, prev.size());
  if (prev != expected_prev) {
    message = "prev_digest mismatch at record " + std::to_string(seq);
    return false;
  }
  Digest stored{};
  std::memcpy(stored.data(), bytes + kRecordDigestOffset, stored.size());
  const Digest computed =
      sha256::Sha256Digest(bytes + 4, kRecordDigestInputSize);
  if (stored != computed) {
    message = "record digest mismatch at record " + std::to_string(seq);
    return false;
  }
  out_stored_digest = stored;
  return true;
}

struct ScanOutcome {
  VerifyStatus status{VerifyStatus::kOk};
  std::uint64_t record_count{0};
  std::uint64_t first_bad_seq{0};
  Digest last_digest{};
  std::string message;
  std::vector<AlertEvent> alerts;
};

ScanOutcome ScanLog(const fs::path& log_path, bool decode_alerts,
                    const fs::path& anchor_path_arg, bool require_anchor) {
  ScanOutcome out;
  const Digest genesis = ComputeGenesisDigest();
  out.last_digest = genesis;

  const int fd = ::open(log_path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    out.status = VerifyStatus::kIoError;
    out.message = "cannot open log file: " + std::string(std::strerror(errno));
    return out;
  }

  struct stat st {};
  if (::fstat(fd, &st) != 0) {
    const int saved_errno = errno;
    ::close(fd);
    out.status = VerifyStatus::kIoError;
    out.message = "cannot stat log file: " + std::string(std::strerror(saved_errno));
    return out;
  }
  if (!S_ISREG(st.st_mode)) {
    ::close(fd);
    out.status = VerifyStatus::kIoError;
    out.message = "log file is not a regular file";
    return out;
  }
  if (st.st_size < static_cast<off_t>(kLogHeaderSize)) {
    ::close(fd);
    out.status = VerifyStatus::kInvalidHeader;
    out.message = "log file is shorter than header";
    return out;
  }

  std::array<std::uint8_t, kLogHeaderSize> header{};
  if (!ReadAllAt(fd, 0, header.data(), header.size())) {
    const int saved_errno = errno;
    ::close(fd);
    out.status = VerifyStatus::kIoError;
    out.message = "failed to read log header: " + std::string(std::strerror(saved_errno));
    return out;
  }
  if (!std::equal(kLogFileMagic.begin(), kLogFileMagic.end(),
                  header.begin())) {
    ::close(fd);
    out.status = VerifyStatus::kInvalidHeader;
    out.message = "invalid log file magic";
    return out;
  }
  if (LoadU32LE(header.data() + 8) != kLogFileVersion ||
      LoadU32LE(header.data() + 12) != 0) {
    ::close(fd);
    out.status = VerifyStatus::kInvalidHeader;
    out.message = "unsupported log header version";
    return out;
  }
  Digest stored_genesis{};
  std::memcpy(stored_genesis.data(), header.data() + 16, 32);
  const Digest computed_genesis = sha256::Sha256Digest(header.data(), 16);
  if (stored_genesis != computed_genesis || stored_genesis != genesis) {
    ::close(fd);
    out.status = VerifyStatus::kInvalidHeader;
    out.message = "log genesis digest mismatch";
    return out;
  }

  const std::uint64_t file_size = static_cast<std::uint64_t>(st.st_size);
  const std::uint64_t body_size = file_size - kLogHeaderSize;
  const std::uint64_t full_count = body_size / kRecordSize;
  const std::uint64_t partial_bytes = body_size % kRecordSize;

  Digest running = genesis;
  std::uint64_t count = 0;
  AnchorData anchor;
  bool anchor_ok = true;
  std::string anchor_error;
  if (require_anchor) {
    const fs::path anchor_path =
        anchor_path_arg.empty() ? DefaultAnchorPath(log_path) : anchor_path_arg;
    anchor_ok = ReadAnchorFile(anchor_path, anchor, anchor_error);
  }
  Digest checkpoint_digest{};
  bool have_checkpoint = false;
  std::array<std::uint8_t, kRecordSize> record{};
  for (std::uint64_t i = 0; i < full_count; ++i) {
    const std::uint64_t offset =
        kLogHeaderSize + i * static_cast<std::uint64_t>(kRecordSize);
    if (!ReadAllAt(fd, offset, record.data(), record.size())) {
      const int saved_errno = errno;
      ::close(fd);
      out.status = VerifyStatus::kIoError;
      out.record_count = count;
      out.last_digest = count == 0 ? genesis : running;
      out.message = "failed to read log record: " +
                    std::string(std::strerror(saved_errno));
      return out;
    }
    Digest stored_digest{};
    std::string message;
    if (!ValidateRecordBytes(record.data(), i + 1, running, stored_digest,
                             message)) {
      ::close(fd);
      out.status = VerifyStatus::kChainBroken;
      out.record_count = count;
      out.first_bad_seq = i + 1;
      out.last_digest = count == 0 ? genesis : running;
      out.message = std::move(message);
      return out;
    }
    if (decode_alerts) {
      out.alerts.push_back(DecodePayload(record.data() + kRecordPayloadOffset));
    }
    running = stored_digest;
    ++count;
    if (require_anchor && anchor_ok && i + 1 == anchor.record_count) {
      checkpoint_digest = stored_digest;
      have_checkpoint = true;
    }
  }

  const Digest last_digest = count == 0 ? genesis : running;
  out.record_count = count;
  out.last_digest = last_digest;

  if (partial_bytes > 0) {
    ::close(fd);
    out.status = VerifyStatus::kIncompleteRecord;
    out.first_bad_seq = count + 1;
    out.message = "trailing incomplete record: " +
                  std::to_string(partial_bytes) + " bytes";
    return out;
  }

  if (require_anchor) {
    if (!anchor_ok) {
      ::close(fd);
      out.status = VerifyStatus::kInvalidAnchor;
      out.message = std::move(anchor_error);
      return out;
    }
    if (count < anchor.record_count) {
      ::close(fd);
      out.status = VerifyStatus::kTailTruncatedAgainstAnchor;
      out.first_bad_seq = count + 1;
      out.message = "log has " + std::to_string(count) +
                    " records but anchor expects " +
                    std::to_string(anchor.record_count);
      return out;
    }
    if (count == anchor.record_count) {
      if (last_digest != anchor.last_digest) {
        ::close(fd);
        out.status = VerifyStatus::kAnchorMismatch;
        out.first_bad_seq = count;
        out.message = "log tail digest does not match anchor checkpoint";
        return out;
      }
    } else {
      bool checkpoint_ok = false;
      if (anchor.record_count == 0) {
        checkpoint_ok = (anchor.last_digest == genesis);
      } else {
        checkpoint_ok =
            have_checkpoint && checkpoint_digest == anchor.last_digest;
      }
      if (!checkpoint_ok) {
        ::close(fd);
        out.status = VerifyStatus::kAnchorMismatch;
        out.first_bad_seq = anchor.record_count + 1;
        out.message = "anchor checkpoint does not match log record " +
                      std::to_string(anchor.record_count);
        return out;
      }
      out.message = "log is ahead of anchor by " +
                    std::to_string(count - anchor.record_count) + " record(s)";
    }
  }

  ::close(fd);
  out.status = VerifyStatus::kOk;
  return out;
}

VerifyResult ToVerifyResult(ScanOutcome&& outcome) {
  VerifyResult result;
  result.status = outcome.status;
  result.record_count = outcome.record_count;
  result.first_bad_seq = outcome.first_bad_seq;
  result.last_digest = outcome.last_digest;
  result.message = std::move(outcome.message);
  return result;
}

}  // namespace

fs::path DefaultAnchorPath(const fs::path& log_path) {
  return fs::path(log_path.string() + ".anchor");
}

VerifyResult VerifyAuditLog(const fs::path& log_path,
                            const fs::path& anchor_path, bool require_anchor) {
  return ToVerifyResult(ScanLog(log_path, false, anchor_path, require_anchor));
}

VerifyResult ReadAuditLog(const fs::path& log_path, std::vector<AlertEvent>& out,
                          const fs::path& anchor_path, bool require_anchor) {
  ScanOutcome outcome = ScanLog(log_path, true, anchor_path, require_anchor);
  out.clear();
  if (outcome.status == VerifyStatus::kOk) {
    out = std::move(outcome.alerts);
  }
  return ToVerifyResult(std::move(outcome));
}

AuditLogWriter::AuditLogWriter(AuditLogOptions options)
    : options_(std::move(options)) {}

AuditLogWriter::~AuditLogWriter() {
  if (fd_ >= 0) {
    (void)Close();
  }
}

bool AuditLogWriter::Fail(std::string message, std::string* error) {
  last_error_ = message;
  if (error != nullptr) {
    *error = std::move(message);
  }
  return false;
}

bool AuditLogWriter::Open(const fs::path& log_path, std::string* error) {
  if (fd_ >= 0) {
    return Fail("audit log writer already open", error);
  }
  last_error_.clear();
  const fs::path anchor_path = options_.anchor_path.empty()
                                   ? DefaultAnchorPath(log_path)
                                   : options_.anchor_path;
  const sha256::Digest genesis_digest = ComputeGenesisDigest();

  std::error_code ec;
  const bool anchor_exists = fs::exists(anchor_path, ec);
  if (ec) {
    return Fail("cannot stat anchor file: " + ec.message(), error);
  }

  int fd = ::open(log_path.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC,
                  0644);
  bool created = true;
  if (fd < 0) {
    if (errno != EEXIST) {
      return Fail("cannot open log file: " + std::string(std::strerror(errno)),
                  error);
    }
    created = false;
    fd = ::open(log_path.c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0) {
      return Fail("cannot open log file: " + std::string(std::strerror(errno)),
                  error);
    }
  }
  auto fail_open = [&](std::string message) -> bool {
    ::close(fd);
    if (created) {
      ::unlink(log_path.c_str());
    }
    return Fail(std::move(message), error);
  };

  struct stat st {};
  if (::fstat(fd, &st) != 0) {
    return fail_open("cannot stat log file: " +
                     std::string(std::strerror(errno)));
  }
  if (!S_ISREG(st.st_mode)) {
    return fail_open("log file is not a regular file");
  }

  if (created) {
    if (anchor_exists) {
      AnchorData anchor;
      std::string anchor_error;
      if (!ReadAnchorFile(anchor_path, anchor, anchor_error)) {
        return fail_open("anchor file exists but is invalid: " + anchor_error);
      }
      if (anchor.record_count != 0 || anchor.last_digest != genesis_digest) {
        return fail_open(
            "anchor reports existing records but log file is missing (tamper)");
      }
    }
    const std::vector<std::uint8_t> header = EncodeHeader(genesis_digest);
    if (!WriteAllAt(fd, 0, header.data(), header.size())) {
      return fail_open("failed to write log header: " +
                       std::string(std::strerror(errno)));
    }
    if (!FsyncFd(fd)) {
      return fail_open("failed to fsync log header: " +
                       std::string(std::strerror(errno)));
    }
    std::string anchor_error;
    if (!WriteAnchorFile(anchor_path, 0, genesis_digest, &anchor_error)) {
      return fail_open("failed to write initial anchor: " + anchor_error);
    }
    log_path_ = log_path;
    anchor_path_ = anchor_path;
    genesis_digest_ = genesis_digest;
    fd_ = fd;
    record_count_ = 0;
    last_digest_ = genesis_digest;
    next_offset_ = kLogHeaderSize;
    return true;
  }

  if (st.st_size < static_cast<off_t>(kLogHeaderSize)) {
    return fail_open("invalid log header: file is shorter than header");
  }
  std::array<std::uint8_t, kLogHeaderSize> header{};
  if (!ReadAllAt(fd, 0, header.data(), header.size())) {
    return fail_open("failed to read log header: " +
                     std::string(std::strerror(errno)));
  }
  if (!std::equal(kLogFileMagic.begin(), kLogFileMagic.end(),
                  header.begin())) {
    return fail_open("invalid log header: bad magic");
  }
  if (LoadU32LE(header.data() + 8) != kLogFileVersion ||
      LoadU32LE(header.data() + 12) != 0) {
    return fail_open("invalid log header: unsupported version");
  }
  Digest stored_genesis{};
  std::memcpy(stored_genesis.data(), header.data() + 16, 32);
  const Digest computed_genesis = sha256::Sha256Digest(header.data(), 16);
  if (stored_genesis != computed_genesis ||
      stored_genesis != genesis_digest) {
    return fail_open("invalid log header: genesis digest mismatch");
  }

  const std::uint64_t file_size = static_cast<std::uint64_t>(st.st_size);
  const std::uint64_t body_size = file_size - kLogHeaderSize;
  const std::uint64_t full_count = body_size / kRecordSize;
  const std::uint64_t partial_bytes = body_size % kRecordSize;

  AnchorData anchor;
  bool anchor_ok = true;
  std::string anchor_error;
  if (anchor_exists) {
    anchor_ok = ReadAnchorFile(anchor_path, anchor, anchor_error);
  }
  Digest running = genesis_digest;
  Digest checkpoint_digest{};
  bool have_checkpoint = false;
  std::array<std::uint8_t, kRecordSize> record{};
  for (std::uint64_t i = 0; i < full_count; ++i) {
    const std::uint64_t offset =
        kLogHeaderSize + i * static_cast<std::uint64_t>(kRecordSize);
    if (!ReadAllAt(fd, offset, record.data(), record.size())) {
      return fail_open("failed to read log record: " +
                       std::string(std::strerror(errno)));
    }
    Digest stored_digest{};
    std::string message;
    if (!ValidateRecordBytes(record.data(), i + 1, running, stored_digest,
                             message)) {
      return fail_open("log tampered: " + message);
    }
    running = stored_digest;
    if (anchor_exists && anchor_ok && i + 1 == anchor.record_count) {
      checkpoint_digest = stored_digest;
      have_checkpoint = true;
    }
  }
  const Digest last_digest = full_count == 0 ? genesis_digest : running;

  if (anchor_exists) {
    if (!anchor_ok) {
      return fail_open("anchor tampered or invalid: " + anchor_error);
    }
    if (full_count < anchor.record_count) {
      return fail_open("log tail truncation detected: log has " +
                       std::to_string(full_count) +
                       " records but anchor expects " +
                       std::to_string(anchor.record_count));
    }
    if (full_count == anchor.record_count) {
      if (last_digest != anchor.last_digest) {
        return fail_open(
            "log tail digest mismatch against anchor (forged tail)");
      }
    } else {
      bool checkpoint_ok = false;
      if (anchor.record_count == 0) {
        checkpoint_ok = (anchor.last_digest == genesis_digest);
      } else {
        checkpoint_ok =
            have_checkpoint && checkpoint_digest == anchor.last_digest;
      }
      if (!checkpoint_ok) {
        return fail_open(
            "log ahead of anchor but anchor checkpoint digest does not match "
            "(tamper)");
      }
    }
    if (partial_bytes > 0) {
      const std::uint64_t valid_size =
          kLogHeaderSize + full_count * static_cast<std::uint64_t>(kRecordSize);
      if (!FtruncateFd(fd, static_cast<off_t>(valid_size))) {
        return fail_open("failed to truncate partial tail: " +
                         std::string(std::strerror(errno)));
      }
      (void)FsyncFd(fd);
    }
    if (full_count > anchor.record_count) {
      std::string anchor_write_error;
      if (!WriteAnchorFile(anchor_path, full_count, last_digest,
                           &anchor_write_error)) {
        return fail_open("failed to update anchor during recovery: " +
                         anchor_write_error);
      }
    }
  } else {
    if (full_count > 0 || partial_bytes > 0) {
      if (!options_.allow_missing_anchor) {
        return fail_open("anchor file missing for non-empty audit log");
      }
      if (partial_bytes > 0) {
        const std::uint64_t valid_size =
            kLogHeaderSize +
            full_count * static_cast<std::uint64_t>(kRecordSize);
        if (!FtruncateFd(fd, static_cast<off_t>(valid_size))) {
          return fail_open("failed to truncate partial tail: " +
                           std::string(std::strerror(errno)));
        }
        (void)FsyncFd(fd);
      }
      std::string anchor_write_error;
      if (!WriteAnchorFile(anchor_path, full_count, last_digest,
                           &anchor_write_error)) {
        return fail_open("failed to write anchor during recovery: " +
                         anchor_write_error);
      }
    } else {
      std::string anchor_write_error;
      if (!WriteAnchorFile(anchor_path, 0, genesis_digest,
                           &anchor_write_error)) {
        return fail_open("failed to write initial anchor: " +
                         anchor_write_error);
      }
    }
  }

  log_path_ = log_path;
  anchor_path_ = anchor_path;
  genesis_digest_ = genesis_digest;
  fd_ = fd;
  record_count_ = full_count;
  last_digest_ = last_digest;
  next_offset_ =
      kLogHeaderSize + full_count * static_cast<std::uint64_t>(kRecordSize);
  return true;
}

bool AuditLogWriter::Append(const AlertEvent& alert) {
  if (fd_ < 0) {
    return Fail("audit log writer is not open", nullptr);
  }
  const std::uint64_t seq = record_count_ + 1;
  const std::vector<std::uint8_t> payload = EncodePayload(alert);
  Digest record_digest{};
  const std::vector<std::uint8_t> record =
      BuildRecord(seq, last_digest_, payload, record_digest);
  if (!WriteAllAt(fd_, next_offset_, record.data(), record.size())) {
    return Fail("failed to append audit record: " +
                    std::string(std::strerror(errno)),
                nullptr);
  }
  record_count_ = seq;
  last_digest_ = record_digest;
  next_offset_ += kRecordSize;
  if (options_.sync_every_record) {
    if (!FsyncFd(fd_)) {
      return Fail("failed to fsync audit log: " +
                      std::string(std::strerror(errno)),
                  nullptr);
    }
    if (!UpdateAnchor()) {
      return false;
    }
  }
  return true;
}

void AuditLogWriter::OnAlert(const AlertEvent& alert) { (void)Append(alert); }

bool AuditLogWriter::UpdateAnchor(std::string* error) {
  if (fd_ < 0) {
    return Fail("audit log writer is not open", error);
  }
  std::string anchor_error;
  if (!WriteAnchorFile(anchor_path_, record_count_, last_digest_,
                       &anchor_error)) {
    return Fail("failed to update anchor: " + anchor_error, error);
  }
  return true;
}

bool AuditLogWriter::Sync(std::string* error) {
  if (fd_ < 0) {
    return Fail("audit log writer is not open", error);
  }
  if (!FsyncFd(fd_)) {
    return Fail("failed to fsync audit log: " +
                    std::string(std::strerror(errno)),
                error);
  }
  return UpdateAnchor(error);
}

bool AuditLogWriter::Close(std::string* error) {
  if (fd_ < 0) {
    return true;
  }
  const int fd = fd_;
  fd_ = -1;
  bool ok = true;
  std::string failure;
  if (!FsyncFd(fd)) {
    ok = false;
    failure =
        "failed to fsync audit log on close: " + std::string(std::strerror(errno));
  }
  if (ok) {
    std::string anchor_error;
    if (!WriteAnchorFile(anchor_path_, record_count_, last_digest_,
                         &anchor_error)) {
      ok = false;
      failure = "failed to update anchor on close: " + anchor_error;
    }
  }
  if (::close(fd) != 0 && ok) {
    ok = false;
    failure = "failed to close audit log: " + std::string(std::strerror(errno));
  }
  if (!ok) {
    return Fail(std::move(failure), error);
  }
  return true;
}

}  // namespace surveillance
