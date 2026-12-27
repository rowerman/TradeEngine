#include "surveillance/event_log.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <utility>

namespace surveillance {

namespace {

using event_log_format::kFileHeaderSize;
using event_log_format::kFileMagic;
using event_log_format::kFileVersion;
using event_log_format::kPayloadSize;
using event_log_format::kRecordHeaderSize;
using event_log_format::kRecordMagic;
using event_log_format::kRecordSize;
using event_log_format::kRecordChecksumSize;

static_assert(kRecordSize ==
              kRecordHeaderSize + kPayloadSize + kRecordChecksumSize);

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

void StoreI64LE(std::uint8_t* out, std::int64_t value) noexcept {
  StoreU64LE(out, std::bit_cast<std::uint64_t>(value));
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

std::int64_t LoadI64LE(const std::uint8_t* data) noexcept {
  return std::bit_cast<std::int64_t>(LoadU64LE(data));
}

std::uint32_t Crc32(const std::uint8_t* data, std::size_t size) noexcept {
  std::uint32_t crc = 0xFFFFFFFFu;
  for (std::size_t i = 0; i < size; ++i) {
    crc ^= static_cast<std::uint32_t>(data[i]);
    for (int bit = 0; bit < 8; ++bit) {
      const std::uint32_t mask = (crc & 1u) != 0 ? 0xEDB88320u : 0u;
      crc = (crc >> 1) ^ mask;
    }
  }
  return crc ^ 0xFFFFFFFFu;
}

void EncodePayload(const SurveillanceEvent& event, std::uint8_t* out) noexcept {
  StoreU64LE(out + 0, event.event_ts_ns);
  StoreU64LE(out + 8, event.seq_no);
  StoreU64LE(out + 16, event.seq_end);
  out[24] = static_cast<std::uint8_t>(event.event_kind);
  out[25] = static_cast<std::uint8_t>(event.side);
  out[26] = static_cast<std::uint8_t>(event.order_type);
  out[27] = static_cast<std::uint8_t>(event.session_phase);
  StoreU32LE(out + 28, event.symbol_id);
  StoreU64LE(out + 32, event.account_id);
  StoreU64LE(out + 40, event.counterparty_id);
  StoreU64LE(out + 48, event.order_id);
  StoreU64LE(out + 56, event.trade_id);
  StoreI64LE(out + 64, event.price);
  StoreI64LE(out + 72, event.qty);
  StoreI64LE(out + 80, event.reference_price);
}

bool DecodePayload(const std::uint8_t* in, SurveillanceEvent& out) noexcept {
  const std::uint8_t kind = in[24];
  const std::uint8_t side = in[25];
  const std::uint8_t order_type = in[26];
  const std::uint8_t session_phase = in[27];
  if (kind > static_cast<std::uint8_t>(SurveillanceEventKind::kGap) ||
      side > static_cast<std::uint8_t>(trading::Side::kSell) ||
      order_type > static_cast<std::uint8_t>(trading::OrderType::kFOK) ||
      session_phase > static_cast<std::uint8_t>(trading::SessionPhase::kClosed)) {
    return false;
  }

  SurveillanceEvent event{};
  event.event_ts_ns = LoadU64LE(in + 0);
  event.seq_no = LoadU64LE(in + 8);
  event.seq_end = LoadU64LE(in + 16);
  event.event_kind = static_cast<SurveillanceEventKind>(kind);
  event.side = static_cast<trading::Side>(side);
  event.order_type = static_cast<trading::OrderType>(order_type);
  event.session_phase = static_cast<trading::SessionPhase>(session_phase);
  event.symbol_id = LoadU32LE(in + 28);
  event.account_id = LoadU64LE(in + 32);
  event.counterparty_id = LoadU64LE(in + 40);
  event.order_id = LoadU64LE(in + 48);
  event.trade_id = LoadU64LE(in + 56);
  event.price = LoadI64LE(in + 64);
  event.qty = LoadI64LE(in + 72);
  event.reference_price = LoadI64LE(in + 80);
  out = event;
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

bool FsyncFd(int fd) noexcept {
  while (::fsync(fd) != 0) {
    if (errno == EINTR) {
      continue;
    }
    return false;
  }
  return true;
}

}  // namespace

EventLogWriter::~EventLogWriter() {
  if (fd_ >= 0) {
    (void)Close();
  }
}

bool EventLogWriter::Fail(std::string message, std::string* error) {
  last_error_ = message;
  if (error != nullptr) {
    *error = std::move(message);
  }
  return false;
}

bool EventLogWriter::Open(const std::filesystem::path& path,
                          std::string* error) {
  if (fd_ >= 0) {
    return Fail("event log writer already open", error);
  }
  last_error_.clear();

  const int fd =
      ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
  if (fd < 0) {
    return Fail("cannot open event log for writing: " +
                    std::string(std::strerror(errno)),
                error);
  }

  std::array<std::uint8_t, kFileHeaderSize> header{};
  std::copy(kFileMagic.begin(), kFileMagic.end(), header.begin());
  StoreU32LE(header.data() + 8, kFileVersion);
  StoreU32LE(header.data() + 12, 0);
  if (!WriteAll(fd, header.data(), header.size())) {
    const int saved_errno = errno;
    ::close(fd);
    return Fail("failed to write event log header: " +
                    std::string(std::strerror(saved_errno)),
                error);
  }

  fd_ = fd;
  event_count_ = 0;
  return true;
}

bool EventLogWriter::Append(const SurveillanceEvent& event) {
  if (fd_ < 0) {
    return Fail("event log writer is not open", nullptr);
  }

  std::array<std::uint8_t, kRecordSize> record{};
  StoreU32LE(record.data(), kRecordMagic);
  StoreU32LE(record.data() + 4, static_cast<std::uint32_t>(kPayloadSize));
  EncodePayload(event, record.data() + 8);
  const std::uint32_t checksum = Crc32(record.data() + 8, kPayloadSize);
  StoreU32LE(record.data() + 8 + kPayloadSize, checksum);

  if (!WriteAll(fd_, record.data(), record.size())) {
    return Fail("failed to append event record: " +
                    std::string(std::strerror(errno)),
                nullptr);
  }
  ++event_count_;
  return true;
}

bool EventLogWriter::Close(std::string* error) {
  if (fd_ < 0) {
    return true;
  }
  const int fd = fd_;
  fd_ = -1;
  bool ok = true;
  std::string failure;
  if (!FsyncFd(fd)) {
    ok = false;
    failure = "failed to fsync event log: " + std::string(std::strerror(errno));
  }
  if (::close(fd) != 0 && ok) {
    ok = false;
    failure = "failed to close event log: " + std::string(std::strerror(errno));
  }
  if (!ok) {
    return Fail(std::move(failure), error);
  }
  return true;
}

EventLogReader::~EventLogReader() { (void)Close(); }

bool EventLogReader::Fail(std::string message) {
  had_error_ = true;
  error_ = std::move(message);
  return false;
}

bool EventLogReader::Open(const std::filesystem::path& path,
                          std::string* error) {
  if (fd_ >= 0) {
    Fail("event log reader already open");
    if (error != nullptr) {
      *error = error_;
    }
    return false;
  }
  had_error_ = false;
  eof_ = false;
  offset_ = 0;
  file_size_ = 0;
  event_count_ = 0;
  error_.clear();

  const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    Fail("cannot open event log: " + std::string(std::strerror(errno)));
    if (error != nullptr) {
      *error = error_;
    }
    return false;
  }

  struct stat st {};
  if (::fstat(fd, &st) != 0) {
    const int saved_errno = errno;
    ::close(fd);
    Fail("cannot stat event log: " + std::string(std::strerror(saved_errno)));
    if (error != nullptr) {
      *error = error_;
    }
    return false;
  }
  if (!S_ISREG(st.st_mode)) {
    ::close(fd);
    Fail("event log is not a regular file");
    if (error != nullptr) {
      *error = error_;
    }
    return false;
  }
  if (st.st_size < static_cast<off_t>(kFileHeaderSize)) {
    ::close(fd);
    Fail("truncated event log header: file is shorter than header");
    if (error != nullptr) {
      *error = error_;
    }
    return false;
  }

  std::array<std::uint8_t, kFileHeaderSize> header{};
  if (!ReadAllAt(fd, 0, header.data(), header.size())) {
    const int saved_errno = errno;
    ::close(fd);
    Fail("failed to read event log header: " +
         std::string(std::strerror(saved_errno)));
    if (error != nullptr) {
      *error = error_;
    }
    return false;
  }
  if (!std::equal(kFileMagic.begin(), kFileMagic.end(), header.begin())) {
    ::close(fd);
    Fail("invalid event log header: bad magic");
    if (error != nullptr) {
      *error = error_;
    }
    return false;
  }
  if (LoadU32LE(header.data() + 8) != kFileVersion ||
      LoadU32LE(header.data() + 12) != 0) {
    ::close(fd);
    Fail("invalid event log header: unsupported version");
    if (error != nullptr) {
      *error = error_;
    }
    return false;
  }

  fd_ = fd;
  offset_ = kFileHeaderSize;
  file_size_ = static_cast<std::uint64_t>(st.st_size);
  return true;
}

bool EventLogReader::TryNext(SurveillanceEvent& out) {
  if (fd_ < 0) {
    return Fail("event log reader is not open");
  }
  if (eof_) {
    return false;
  }
  if (had_error_) {
    return false;
  }

  const std::uint64_t remaining = file_size_ - offset_;
  if (remaining == 0) {
    eof_ = true;
    return false;
  }
  if (remaining < kRecordSize) {
    eof_ = true;
    return Fail("truncated event record at offset " +
                std::to_string(offset_) + ": " +
                std::to_string(remaining) + " trailing bytes");
  }

  std::array<std::uint8_t, kRecordSize> record{};
  if (!ReadAllAt(fd_, offset_, record.data(), record.size())) {
    return Fail("failed to read event record: " +
                std::string(std::strerror(errno)));
  }
  if (LoadU32LE(record.data()) != kRecordMagic) {
    return Fail("invalid event record magic at offset " +
                std::to_string(offset_));
  }
  if (LoadU32LE(record.data() + 4) != kPayloadSize) {
    return Fail("invalid event record payload length at offset " +
                std::to_string(offset_));
  }
  const std::uint32_t stored_checksum =
      LoadU32LE(record.data() + 8 + kPayloadSize);
  const std::uint32_t computed_checksum =
      Crc32(record.data() + 8, kPayloadSize);
  if (stored_checksum != computed_checksum) {
    return Fail("event record checksum mismatch at offset " +
                std::to_string(offset_));
  }
  if (!DecodePayload(record.data() + 8, out)) {
    return Fail("invalid event record payload at offset " +
                std::to_string(offset_));
  }

  offset_ += kRecordSize;
  ++event_count_;
  return true;
}

bool EventLogReader::Close() {
  if (fd_ >= 0) {
    ::close(fd_);
    fd_ = -1;
  }
  return true;
}

}  // namespace surveillance
