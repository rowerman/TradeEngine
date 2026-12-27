#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>

#include "surveillance/event_adapter.h"
#include "surveillance/types.h"

namespace surveillance {

// Canonical framed binary layout for independently recorded SurveillanceEvent
// streams. All multi-byte integers are little-endian and every field is
// serialized explicitly (never as raw struct bytes), so logs are portable and
// free of padding/endianness assumptions.
namespace event_log_format {

inline constexpr std::array<std::uint8_t, 8> kFileMagic{
    'S', 'V', 'E', 'V', 'T', '0', '0', '1'};
inline constexpr std::uint32_t kFileVersion = 1;
// Little-endian bytes "SVER".
inline constexpr std::uint32_t kRecordMagic = 0x52455653u;

inline constexpr std::size_t kFileHeaderSize = 16;
inline constexpr std::size_t kPayloadSize = 88;
inline constexpr std::size_t kRecordHeaderSize = 8;
inline constexpr std::size_t kRecordChecksumSize = 4;
inline constexpr std::size_t kRecordSize =
    kRecordHeaderSize + kPayloadSize + kRecordChecksumSize;

}  // namespace event_log_format

// Appends SurveillanceEvents to a canonical binary log. Not thread-safe.
class EventLogWriter {
 public:
  EventLogWriter() = default;
  ~EventLogWriter();

  EventLogWriter(const EventLogWriter&) = delete;
  EventLogWriter& operator=(const EventLogWriter&) = delete;

  // Creates/truncates the log and writes the file header.
  bool Open(const std::filesystem::path& path, std::string* error = nullptr);
  bool Append(const SurveillanceEvent& event);
  // fsyncs and closes the file. Idempotent.
  bool Close(std::string* error = nullptr);

  [[nodiscard]] bool is_open() const noexcept { return fd_ >= 0; }
  [[nodiscard]] std::uint64_t event_count() const noexcept {
    return event_count_;
  }
  [[nodiscard]] const std::string& last_error() const noexcept {
    return last_error_;
  }

 private:
  bool Fail(std::string message, std::string* error);
  int fd_{-1};
  std::uint64_t event_count_{0};
  std::string last_error_;
};

// Streaming reader implementing ISurveillanceEventSource. TryNext returns
// false at clean EOF with had_error() == false, or on truncated/corrupt input
// with had_error() == true and a descriptive error().
class EventLogReader : public ISurveillanceEventSource {
 public:
  EventLogReader() = default;
  ~EventLogReader() override;

  EventLogReader(const EventLogReader&) = delete;
  EventLogReader& operator=(const EventLogReader&) = delete;

  // Validates the file header. Returns false (and sets error()/had_error())
  // on I/O failure, truncated header, bad magic or unsupported version.
  bool Open(const std::filesystem::path& path, std::string* error = nullptr);
  bool TryNext(SurveillanceEvent& out) override;
  bool Close();

  [[nodiscard]] bool is_open() const noexcept { return fd_ >= 0; }
  [[nodiscard]] bool had_error() const noexcept { return had_error_; }
  [[nodiscard]] const std::string& error() const noexcept { return error_; }
  [[nodiscard]] std::uint64_t event_count() const noexcept {
    return event_count_;
  }

 private:
  bool Fail(std::string message);
  int fd_{-1};
  bool had_error_{false};
  bool eof_{false};
  std::uint64_t offset_{0};
  std::uint64_t file_size_{0};
  std::uint64_t event_count_{0};
  std::string error_;
};

}  // namespace surveillance
