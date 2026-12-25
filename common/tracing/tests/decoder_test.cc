#include "mmap_ring_file.h"

#include "te/tracing/decoder.h"
#include "te/tracing/types.h"

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <string_view>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <utility>
#include <vector>

static_assert(__cplusplus == 201703L,
              "F3.2 decoder tests must use C++17");

namespace {

using te::tracing::DecodeOptions;
using te::tracing::DecodeStats;
using te::tracing::DecodeFile;
using te::tracing::EscapeJsonString;
using te::tracing::ExportPerfettoJson;
using te::tracing::TraceDecoder;
using te::tracing::TraceRecord;
using te::tracing::internal::FileHeader;
using te::tracing::internal::MmapRingFile;
using te::tracing::kBegin;
using te::tracing::kEnd;
using te::tracing::kInstant;

bool Check(bool condition, const char* message) {
  if (!condition) {
    std::fprintf(stderr, "%s\n", message);
  }
  return condition;
}

std::size_t CountOccurrences(std::string_view text,
                             std::string_view needle) {
  if (needle.empty()) {
    return 0;
  }
  std::size_t count = 0;
  std::size_t position = 0;
  while ((position = text.find(needle, position)) !=
         std::string_view::npos) {
    ++count;
    position += needle.size();
  }
  return count;
}

class TempFile final {
 public:
  TempFile() : path_("/tmp/te_tracing_decoder_XXXXXX") {
    const int fd = ::mkstemp(path_.data());
    if (fd >= 0) {
      (void)::close(fd);
      (void)::unlink(path_.c_str());
    } else {
      path_.clear();
    }
  }

  ~TempFile() {
    if (!path_.empty()) {
      (void)::unlink(path_.c_str());
    }
  }

  TempFile(const TempFile&) = delete;
  TempFile& operator=(const TempFile&) = delete;

  const std::string& path() const noexcept { return path_; }

 private:
  std::string path_;
};

bool ReadAll(int fd, std::string& contents) {
  contents.clear();
  char buffer[4096];
  for (;;) {
    const ssize_t result = ::read(fd, buffer, sizeof(buffer));
    if (result > 0) {
      contents.append(buffer, static_cast<std::size_t>(result));
      continue;
    }
    if (result == 0) {
      return true;
    }
    if (errno == EINTR) {
      continue;
    }
    return false;
  }
}

bool ReadFile(const std::string& path, std::string& contents) {
  const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    return false;
  }
  const bool ok = ReadAll(fd, contents);
  const bool closed = ::close(fd) == 0;
  return ok && closed;
}

bool PatchFile(const std::string& path,
               std::uint64_t offset,
               const void* data,
               std::size_t size) {
  const int fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
  if (fd < 0) {
    return false;
  }
  const ssize_t result =
      ::pwrite(fd, data, size, static_cast<off_t>(offset));
  const bool ok = result == static_cast<ssize_t>(size);
  const bool closed = ::close(fd) == 0;
  return ok && closed;
}

TraceRecord MakeMaxRecord() {
  TraceRecord record{};
  record.timestamp_ns = 1000;
  record.trace_id = UINT64_MAX;
  record.span_id = UINT64_MAX;
  record.parent_span_id = UINT64_MAX;
  record.arg0 = UINT64_MAX;
  record.arg1 = UINT64_MAX;
  record.thread_id = 1234;
  record.event_id = 7;
  record.phase = kBegin;
  record.module_id = 9;
  record.sequence = UINT64_MAX;
  return record;
}

TraceRecord MakeMiddleRecord() {
  TraceRecord record{};
  record.timestamp_ns = 2000;
  record.trace_id = 42;
  record.span_id = 43;
  record.parent_span_id = 42;
  record.arg0 = UINT64_MAX;
  record.arg1 = UINT64_MAX - 1;
  record.thread_id = 88;
  record.event_id = 7;
  record.phase = kEnd;
  record.module_id = 4;
  record.sequence = UINT64_MAX - 1;
  return record;
}

TraceRecord MakeInstantRecord() {
  TraceRecord record{};
  record.timestamp_ns = 3000;
  record.trace_id = UINT64_MAX;
  record.span_id = UINT64_MAX - 1;
  record.parent_span_id = UINT64_MAX;
  record.arg0 = UINT64_MAX - 2;
  record.arg1 = 1;
  record.thread_id = 1234;
  record.event_id = 11;
  record.phase = kInstant;
  record.module_id = 9;
  record.sequence = UINT64_MAX - 2;
  return record;
}

TraceRecord MakeSequencedRecord(std::uint64_t sequence) {
  TraceRecord record{};
  record.timestamp_ns = (sequence + 1u) * 1000u;
  record.trace_id = sequence + 1u;
  record.span_id = sequence + 101u;
  record.parent_span_id = sequence + 201u;
  record.arg0 = sequence + 301u;
  record.arg1 = sequence + 401u;
  record.thread_id = static_cast<std::uint32_t>(sequence + 501u);
  record.event_id = static_cast<std::uint16_t>(sequence + 1u);
  record.phase = static_cast<std::uint8_t>(sequence % 3u);
  record.module_id = static_cast<std::uint8_t>(sequence + 1u);
  record.sequence = sequence;
  return record;
}

bool SameRecord(const TraceRecord& actual,
                const TraceRecord& expected) {
  return actual.timestamp_ns == expected.timestamp_ns &&
         actual.trace_id == expected.trace_id &&
         actual.span_id == expected.span_id &&
         actual.parent_span_id == expected.parent_span_id &&
         actual.arg0 == expected.arg0 &&
         actual.arg1 == expected.arg1 &&
         actual.thread_id == expected.thread_id &&
         actual.event_id == expected.event_id &&
         actual.phase == expected.phase &&
         actual.module_id == expected.module_id &&
         actual.sequence == expected.sequence;
}

bool WriteTraceFile(const std::string& path,
                    const std::vector<TraceRecord>& records,
                    std::uint64_t capacity) {
  auto writer = MmapRingFile::CreateOrOpen(path, capacity);
  if (writer == nullptr) {
    return false;
  }
  for (const TraceRecord& record : records) {
    if (!writer->Write(record)) {
      return false;
    }
  }
  writer.reset();
  return true;
}

class StrictJson final {
 public:
  explicit StrictJson(std::string_view input)
      : input_(input), position_(0) {}

  bool Valid() {
    SkipWhitespace();
    if (!ParseValue(0)) {
      return false;
    }
    SkipWhitespace();
    return position_ == input_.size();
  }

 private:
  void SkipWhitespace() {
    while (position_ < input_.size()) {
      const char character = input_[position_];
      if (character == ' ' || character == '\t' ||
          character == '\n' || character == '\r') {
        ++position_;
      } else {
        break;
      }
    }
  }

  bool Consume(char expected) {
    if (position_ >= input_.size() ||
        input_[position_] != expected) {
      return false;
    }
    ++position_;
    return true;
  }

  bool ParseValue(std::size_t depth) {
    if (depth > 64 || position_ >= input_.size()) {
      return false;
    }
    switch (input_[position_]) {
      case '{':
        return ParseObject(depth);
      case '[':
        return ParseArray(depth);
      case '"':
        return ParseString();
      case 't':
        return ConsumeLiteral("true");
      case 'f':
        return ConsumeLiteral("false");
      case 'n':
        return ConsumeLiteral("null");
      default:
        return ParseNumber();
    }
  }

  bool ParseObject(std::size_t depth) {
    if (!Consume('{')) {
      return false;
    }
    SkipWhitespace();
    if (Consume('}')) {
      return true;
    }
    for (;;) {
      SkipWhitespace();
      if (!ParseString()) {
        return false;
      }
      SkipWhitespace();
      if (!Consume(':')) {
        return false;
      }
      SkipWhitespace();
      if (!ParseValue(depth + 1)) {
        return false;
      }
      SkipWhitespace();
      if (Consume('}')) {
        return true;
      }
      if (!Consume(',')) {
        return false;
      }
    }
  }

  bool ParseArray(std::size_t depth) {
    if (!Consume('[')) {
      return false;
    }
    SkipWhitespace();
    if (Consume(']')) {
      return true;
    }
    for (;;) {
      SkipWhitespace();
      if (!ParseValue(depth + 1)) {
        return false;
      }
      SkipWhitespace();
      if (Consume(']')) {
        return true;
      }
      if (!Consume(',')) {
        return false;
      }
    }
  }

  static bool IsHexDigit(char character) {
    return (character >= '0' && character <= '9') ||
           (character >= 'a' && character <= 'f') ||
           (character >= 'A' && character <= 'F');
  }

  bool ParseString() {
    if (!Consume('"')) {
      return false;
    }
    while (position_ < input_.size()) {
      const unsigned char character =
          static_cast<unsigned char>(input_[position_++]);
      if (character == '"') {
        return true;
      }
      if (character < 0x20u) {
        return false;
      }
      if (character != '\\') {
        continue;
      }
      if (position_ >= input_.size()) {
        return false;
      }
      const char escape = input_[position_++];
      if (escape == '"' || escape == '\\' || escape == '/' ||
          escape == 'b' || escape == 'f' || escape == 'n' ||
          escape == 'r' || escape == 't') {
        continue;
      }
      if (escape != 'u' || position_ + 4u > input_.size()) {
        return false;
      }
      for (std::size_t index = 0; index < 4u; ++index) {
        if (!IsHexDigit(input_[position_ + index])) {
          return false;
        }
      }
      position_ += 4u;
    }
    return false;
  }

  bool ParseNumber() {
    if (position_ < input_.size() && input_[position_] == '-') {
      ++position_;
    }
    if (position_ >= input_.size()) {
      return false;
    }
    if (input_[position_] == '0') {
      ++position_;
      if (position_ < input_.size() &&
          input_[position_] >= '0' &&
          input_[position_] <= '9') {
        return false;
      }
    } else if (input_[position_] >= '1' &&
               input_[position_] <= '9') {
      while (position_ < input_.size() &&
             input_[position_] >= '0' &&
             input_[position_] <= '9') {
        ++position_;
      }
    } else {
      return false;
    }

    if (position_ < input_.size() && input_[position_] == '.') {
      ++position_;
      const std::size_t digits_begin = position_;
      while (position_ < input_.size() &&
             input_[position_] >= '0' &&
             input_[position_] <= '9') {
        ++position_;
      }
      if (position_ == digits_begin) {
        return false;
      }
    }
    if (position_ < input_.size() &&
        (input_[position_] == 'e' || input_[position_] == 'E')) {
      ++position_;
      if (position_ < input_.size() &&
          (input_[position_] == '+' || input_[position_] == '-')) {
        ++position_;
      }
      const std::size_t digits_begin = position_;
      while (position_ < input_.size() &&
             input_[position_] >= '0' &&
             input_[position_] <= '9') {
        ++position_;
      }
      if (position_ == digits_begin) {
        return false;
      }
    }
    return true;
  }

  bool ConsumeLiteral(std::string_view literal) {
    if (input_.substr(position_, literal.size()) != literal) {
      return false;
    }
    position_ += literal.size();
    return true;
  }

  std::string_view input_;
  std::size_t position_;
};

struct ProcessResult {
  bool started = false;
  bool exited_normally = false;
  int exit_code = -1;
  int signal = 0;
  std::string stdout_text;
  std::string stderr_text;
};

ProcessResult RunCommand(const std::string& program,
                         const std::vector<std::string>& arguments) {
  ProcessResult result;
  int stdout_pipe[2] = {-1, -1};
  int stderr_pipe[2] = {-1, -1};
  if (::pipe(stdout_pipe) != 0) {
    return result;
  }
  if (::pipe(stderr_pipe) != 0) {
    (void)::close(stdout_pipe[0]);
    (void)::close(stdout_pipe[1]);
    return result;
  }

  const pid_t child = ::fork();
  if (child < 0) {
    (void)::close(stdout_pipe[0]);
    (void)::close(stdout_pipe[1]);
    (void)::close(stderr_pipe[0]);
    (void)::close(stderr_pipe[1]);
    return result;
  }
  if (child == 0) {
    (void)::close(stdout_pipe[0]);
    (void)::close(stderr_pipe[0]);
    if (::dup2(stdout_pipe[1], STDOUT_FILENO) < 0 ||
        ::dup2(stderr_pipe[1], STDERR_FILENO) < 0) {
      ::_exit(126);
    }
    (void)::close(stdout_pipe[1]);
    (void)::close(stderr_pipe[1]);

    std::vector<char*> exec_arguments;
    exec_arguments.reserve(arguments.size() + 2u);
    exec_arguments.push_back(const_cast<char*>(program.c_str()));
    for (const std::string& argument : arguments) {
      exec_arguments.push_back(const_cast<char*>(argument.c_str()));
    }
    exec_arguments.push_back(nullptr);
    ::execv(program.c_str(), exec_arguments.data());
    ::_exit(127);
  }

  (void)::close(stdout_pipe[1]);
  (void)::close(stderr_pipe[1]);
  result.started = true;
  const bool stdout_ok =
      ReadAll(stdout_pipe[0], result.stdout_text);
  const bool stderr_ok =
      ReadAll(stderr_pipe[0], result.stderr_text);
  (void)::close(stdout_pipe[0]);
  (void)::close(stderr_pipe[0]);

  int status = 0;
  pid_t waited = 0;
  do {
    waited = ::waitpid(child, &status, 0);
  } while (waited < 0 && errno == EINTR);
  if (waited != child || !stdout_ok || !stderr_ok) {
    return result;
  }
  if (WIFEXITED(status)) {
    result.exited_normally = true;
    result.exit_code = WEXITSTATUS(status);
  } else if (WIFSIGNALED(status)) {
    result.signal = WTERMSIG(status);
  }
  return result;
}

bool TestJsonEscaping() {
  const std::string sample =
      std::string("quote\"slash\\back") + '\b' + '\f' + '\n' +
      '\r' + '\t' + "/";
  const std::string expected =
      "quote\\\"slash\\\\back\\b\\f\\n\\r\\t/";
  bool ok = Check(EscapeJsonString(sample) == expected,
                  "JSON special-character escaping was incorrect");
  ok = Check(TraceDecoder::EscapeJsonString(sample) == expected,
             "TraceDecoder and free JSON escaping helpers differed") &&
       ok;

  std::string all_controls;
  all_controls.push_back('\0');
  for (unsigned value = 1; value < 0x20u; ++value) {
    all_controls.push_back(static_cast<char>(value));
  }
  const std::string escaped = EscapeJsonString(all_controls);
  static constexpr char kHex[] = "0123456789ABCDEF";
  std::string expected_controls;
  for (unsigned value = 0; value < 0x20u; ++value) {
    switch (value) {
      case 0x08u:
        expected_controls.append("\\b");
        break;
      case 0x09u:
        expected_controls.append("\\t");
        break;
      case 0x0Au:
        expected_controls.append("\\n");
        break;
      case 0x0Cu:
        expected_controls.append("\\f");
        break;
      case 0x0Du:
        expected_controls.append("\\r");
        break;
      default:
        expected_controls.append("\\u00");
        expected_controls.push_back(kHex[value >> 4u]);
        expected_controls.push_back(kHex[value & 0x0Fu]);
        break;
    }
  }
  ok = Check(escaped == expected_controls,
             "control-character JSON escaping was incorrect") &&
       ok;
  ok = Check(StrictJson("\"" + escaped + "\"").Valid(),
             "escaped control characters did not form valid JSON") &&
       ok;

  std::string high_bytes;
  for (unsigned value = 0x80u; value <= 0xFFu; ++value) {
    high_bytes.push_back(static_cast<char>(value));
  }
  ok = Check(EscapeJsonString(high_bytes) == high_bytes,
             "high-bit JSON string bytes were altered") &&
       ok;
  ok = Check(StrictJson("\"" + high_bytes + "\"").Valid(),
             "high-bit JSON string bytes did not form valid JSON") &&
       ok;
  return ok;
}

bool TestMatchesPredicates() {
  const TraceRecord first = MakeMaxRecord();
  const TraceRecord middle = MakeMiddleRecord();
  const TraceRecord instant = MakeInstantRecord();

  bool ok = Check(TraceDecoder::Matches(first, DecodeOptions{}),
                  "empty filter rejected a record");

  DecodeOptions options;
  options.trace_id = UINT64_MAX;
  ok = Check(TraceDecoder::Matches(first, options) &&
                 !TraceDecoder::Matches(middle, options) &&
                 TraceDecoder::Matches(instant, options),
             "trace_id filter returned the wrong records") &&
       ok;

  options = DecodeOptions{};
  options.module_id = 4;
  ok = Check(!TraceDecoder::Matches(first, options) &&
                 TraceDecoder::Matches(middle, options) &&
                 !TraceDecoder::Matches(instant, options),
             "module_id filter returned the wrong records") &&
       ok;

  options = DecodeOptions{};
  options.min_timestamp_ns = 2000;
  options.max_timestamp_ns = 3000;
  ok = Check(!TraceDecoder::Matches(first, options) &&
                 TraceDecoder::Matches(middle, options) &&
                 TraceDecoder::Matches(instant, options),
             "time window did not treat bounds as inclusive") &&
       ok;

  options = DecodeOptions{};
  options.min_timestamp_ns = 2000;
  options.max_timestamp_ns = 2000;
  ok = Check(!TraceDecoder::Matches(first, options) &&
                 TraceDecoder::Matches(middle, options) &&
                 !TraceDecoder::Matches(instant, options),
             "single-point time window returned the wrong record") &&
       ok;

  options = DecodeOptions{};
  options.min_timestamp_ns = 3000;
  options.max_timestamp_ns = 2000;
  ok = Check(!TraceDecoder::Matches(first, options) &&
                 !TraceDecoder::Matches(middle, options) &&
                 !TraceDecoder::Matches(instant, options),
             "inverted time window matched a record") &&
       ok;

  TraceRecord zero_ids = MakeMiddleRecord();
  zero_ids.trace_id = 0;
  zero_ids.module_id = 0;
  options = DecodeOptions{};
  options.trace_id = 0;
  ok = Check(TraceDecoder::Matches(zero_ids, options) &&
                 !TraceDecoder::Matches(middle, options),
             "trace_id == 0 was not treated as an active filter") &&
       ok;
  options = DecodeOptions{};
  options.module_id = 0;
  ok = Check(TraceDecoder::Matches(zero_ids, options) &&
                 !TraceDecoder::Matches(middle, options),
             "module_id == 0 was not treated as an active filter") &&
       ok;
  return ok;
}

bool TestDecodeFileAndFilters() {
  TempFile temp;
  if (!Check(!temp.path().empty(),
             "temporary trace path creation failed")) {
    return false;
  }
  const TraceRecord first = MakeMaxRecord();
  const TraceRecord middle = MakeMiddleRecord();
  const TraceRecord instant = MakeInstantRecord();
  const std::vector<TraceRecord> input{first, middle, instant};
  bool ok = Check(WriteTraceFile(temp.path(), input, 8),
                  "failed to write real trace fixture");

  std::vector<TraceRecord> records;
  DecodeStats stats;
  std::string error = "stale";
  ok = Check(DecodeFile(temp.path(), records, {}, &stats, &error),
             "DecodeFile failed on a valid trace file") &&
       ok;
  ok = Check(error.empty() && records.size() == input.size() &&
                 stats.valid_count == 3 &&
                 stats.matched_count == 3 &&
                 stats.filtered_count == 0 &&
                 stats.total_skipped() == 0,
             "unfiltered DecodeFile returned incorrect records or stats") &&
       ok;
  for (std::size_t index = 0;
       index < input.size() && index < records.size();
       ++index) {
    ok = Check(SameRecord(records[index], input[index]),
               "DecodeFile changed a TraceRecord") &&
         ok;
  }

  DecodeOptions options;
  options.trace_id = UINT64_MAX;
  ok = Check(TraceDecoder::DecodeFile(
                 temp.path(), records, options, &stats),
             "trace_id-filtered decode failed") &&
       ok;
  ok = Check(records.size() == 2 &&
                 SameRecord(records[0], first) &&
                 SameRecord(records[1], instant) &&
                 stats.valid_count == 3 &&
                 stats.matched_count == 2 &&
                 stats.filtered_count == 1,
             "trace_id filter or stats were incorrect") &&
       ok;

  options = DecodeOptions{};
  options.module_id = 4;
  ok = Check(DecodeFile(temp.path(), records, options, &stats) &&
                 records.size() == 1 &&
                 SameRecord(records[0], middle) &&
                 stats.matched_count == 1 &&
                 stats.filtered_count == 2,
             "module_id filter or stats were incorrect") &&
       ok;

  options = DecodeOptions{};
  options.min_timestamp_ns = 2000;
  options.max_timestamp_ns = 3000;
  ok = Check(DecodeFile(temp.path(), records, options, &stats) &&
                 records.size() == 2 &&
                 SameRecord(records[0], middle) &&
                 SameRecord(records[1], instant),
             "inclusive time-window filter was incorrect") &&
       ok;

  options = DecodeOptions{};
  options.trace_id = UINT64_MAX;
  options.module_id = 9;
  options.min_timestamp_ns = 1000;
  options.max_timestamp_ns = 1000;
  ok = Check(DecodeFile(temp.path(), records, options, &stats) &&
                 records.size() == 1 &&
                 SameRecord(records[0], first) &&
                 stats.valid_count == 3 &&
                 stats.matched_count == 1 &&
                 stats.filtered_count == 2,
             "combined filters were incorrect") &&
       ok;

  options = DecodeOptions{};
  options.trace_id = UINT64_C(0x1111111111111111);
  ok = Check(DecodeFile(temp.path(), records, options, &stats) &&
                 records.empty() &&
                 stats.valid_count == 3 &&
                 stats.matched_count == 0 &&
                 stats.filtered_count == 3,
             "empty filtered result or stats were incorrect") &&
       ok;

  options = DecodeOptions{};
  options.min_timestamp_ns = 3000;
  options.max_timestamp_ns = 2000;
  ok = Check(DecodeFile(temp.path(), records, options, &stats) &&
                 records.empty() &&
                 stats.valid_count == 3 &&
                 stats.matched_count == 0 &&
                 stats.filtered_count == 3,
             "inverted time window did not yield zero matches") &&
       ok;

  options = DecodeOptions{};
  options.trace_id = 0;
  ok = Check(DecodeFile(temp.path(), records, options, &stats) &&
                 records.empty() &&
                 stats.valid_count == 3 &&
                 stats.matched_count == 0 &&
                 stats.filtered_count == 3,
             "trace_id == 0 filter was ignored") &&
       ok;

  options = DecodeOptions{};
  options.module_id = 0;
  ok = Check(DecodeFile(temp.path(), records, options, &stats) &&
                 records.empty() &&
                 stats.valid_count == 3 &&
                 stats.matched_count == 0 &&
                 stats.filtered_count == 3,
             "module_id == 0 filter was ignored") &&
       ok;

  TempFile missing;
  if (!Check(!missing.path().empty(),
             "missing trace path creation failed")) {
    return false;
  }
  records.resize(4);
  stats.valid_count = 99;
  error = "stale";
  ok = Check(!DecodeFile(missing.path(), records, {}, &stats, &error) &&
                 records.empty() && stats.valid_count == 0 &&
                 stats.total_skipped() == 0 && !error.empty(),
             "missing trace file did not report a clean failure") &&
       ok;
  return ok;
}

bool TestTornAndCorruptStatsForwarding() {
  TempFile temp;
  if (!Check(!temp.path().empty(),
             "temporary trace path creation failed")) {
    return false;
  }
  std::vector<TraceRecord> input;
  for (std::uint64_t sequence = 0; sequence < 5u; ++sequence) {
    input.push_back(MakeSequencedRecord(sequence));
  }
  bool ok = Check(WriteTraceFile(temp.path(), input, 8),
                  "failed to write corruptible trace fixture");

  const std::uint64_t checksum_patched_timestamp =
      UINT64_C(0xDEADBEEF12345678);
  const std::uint64_t corrupt_offset =
      sizeof(FileHeader) + sizeof(te::tracing::RingSlot) +
      offsetof(te::tracing::RingSlot, record) +
      offsetof(TraceRecord, timestamp_ns);
  const std::uint64_t torn_offset =
      sizeof(FileHeader) + 3u * sizeof(te::tracing::RingSlot) +
      offsetof(te::tracing::RingSlot, slot_gen);
  const std::uint64_t odd_generation = 7;
  const std::uint64_t empty_offset =
      sizeof(FileHeader) + 4u * sizeof(te::tracing::RingSlot) +
      offsetof(te::tracing::RingSlot, slot_gen);
  const std::uint64_t zero_generation = 0;

  ok = Check(PatchFile(temp.path(),
                       corrupt_offset,
                       &checksum_patched_timestamp,
                       sizeof(checksum_patched_timestamp)),
             "failed to corrupt slot 1") &&
       ok;
  ok = Check(PatchFile(temp.path(),
                       torn_offset,
                       &odd_generation,
                       sizeof(odd_generation)),
             "failed to tear slot 3") &&
       ok;
  ok = Check(PatchFile(temp.path(),
                       empty_offset,
                       &zero_generation,
                       sizeof(zero_generation)),
             "failed to empty slot 4") &&
       ok;

  std::vector<TraceRecord> records;
  DecodeStats stats;
  ok = Check(DecodeFile(temp.path(), records, {}, &stats),
             "DecodeFile failed on a file with skipped slots") &&
       ok;
  ok = Check(records.size() == 2 &&
                 SameRecord(records[0], input[0]) &&
                 SameRecord(records[1], input[2]) &&
                 stats.valid_count == 2 &&
                 stats.matched_count == 2 &&
                 stats.filtered_count == 0 &&
                 stats.skipped_empty == 1 &&
                 stats.skipped_torn == 1 &&
                 stats.skipped_corrupt == 1 &&
                 stats.total_skipped() == 3,
             "torn/corrupt/empty stats were not forwarded correctly") &&
       ok;

  DecodeOptions options;
  options.module_id = 3;
  ok = Check(TraceDecoder::DecodeFile(
                 temp.path(), records, options, &stats) &&
                 records.size() == 1 &&
                 SameRecord(records[0], input[2]) &&
                 stats.valid_count == 2 &&
                 stats.matched_count == 1 &&
                 stats.filtered_count == 1 &&
                 stats.skipped_empty == 1 &&
                 stats.skipped_torn == 1 &&
                 stats.skipped_corrupt == 1,
             "filtering changed forwarded ring read stats") &&
       ok;
  return ok;
}

bool TestPerfettoExport() {
  const TraceRecord first = MakeMaxRecord();
  const TraceRecord middle = MakeMiddleRecord();
  const TraceRecord instant = MakeInstantRecord();
  const std::vector<TraceRecord> records{first, middle, instant};

  const std::string special_event =
      std::string("ev\"ent\\") + '\b' + '\f' + '\n' + '\r' +
      '\t' + '\x01' + '\x1f' + '\0' + "end";
  const std::string special_module =
      std::string("mod\"ule\\") + '\t' + '\x01' + '\x1f';
  DecodeOptions options;
  options.event_name_lookup = [&special_event](std::uint16_t event_id) {
    if (event_id == 7) {
      return special_event;
    }
    return std::string("instant");
  };
  options.module_name_lookup = [&special_module](std::uint8_t module_id) {
    if (module_id == 9) {
      return special_module;
    }
    return std::string("module four");
  };

  const std::string json = ExportPerfettoJson(records, options);
  bool ok = Check(StrictJson(json).Valid(),
                  "exported Perfetto JSON failed strict parsing");
  ok = Check(CountOccurrences(json, "\"name\":") == 3u &&
                 CountOccurrences(json, "\"cat\":") == 3u,
             "exported JSON event count was incorrect") &&
       ok;
  const std::string escaped_event = EscapeJsonString(special_event);
  const std::string escaped_module = EscapeJsonString(special_module);
  ok = Check(json.find("\"name\":\"" + escaped_event + "\"") !=
                 std::string::npos &&
                 json.find("\"cat\":\"" + escaped_module + "\"") !=
                     std::string::npos &&
                 escaped_event.find("\\u0001") != std::string::npos &&
                 escaped_event.find("\\u001F") != std::string::npos,
             "custom event/module names were not JSON-escaped") &&
       ok;
  ok = Check(json.find("\"ph\":\"B\"") != std::string::npos &&
                 json.find("\"ph\":\"E\"") != std::string::npos &&
                 json.find("\"ph\":\"i\"") != std::string::npos &&
                 CountOccurrences(json, "\"s\":\"t\"") == 1u,
             "Chrome Trace phase mapping was incorrect") &&
       ok;
  ok = Check(json.find("\"ts\":1.000") != std::string::npos &&
                 json.find("\"ts\":2.000") != std::string::npos &&
                 json.find("\"ts\":3.000") != std::string::npos &&
                 json.find("\"pid\":1,\"tid\":1234") !=
                     std::string::npos,
             "timestamp or thread fields were incorrect") &&
       ok;
  ok = Check(json.find("\"timestamp_ns\":\"1000\"") !=
                 std::string::npos &&
                 json.find("\"timestamp_ns\":\"2000\"") !=
                     std::string::npos &&
                 json.find("\"timestamp_ns\":\"3000\"") !=
                     std::string::npos,
             "exact nanosecond timestamps were missing from args") &&
       ok;
  ok = Check(json.find("\"trace_id\":\"18446744073709551615\"") !=
                 std::string::npos &&
                 json.find("\"span_id\":\"18446744073709551615\"") !=
                     std::string::npos &&
                 json.find(
                     "\"parent_span_id\":\"18446744073709551615\"") !=
                     std::string::npos &&
                 json.find("\"arg0\":\"18446744073709551615\"") !=
                     std::string::npos &&
                 json.find("\"arg1\":\"18446744073709551615\"") !=
                     std::string::npos &&
                 json.find("\"sequence\":\"18446744073709551615\"") !=
                     std::string::npos,
             "UINT64_MAX fields were not exported as exact JSON strings") &&
       ok;
  ok = Check(json.find("\"trace_id\":18446744073709551615") ==
                 std::string::npos &&
                 json.find("\"arg0\":18446744073709551615") ==
                     std::string::npos &&
                 json.find("\"sequence\":18446744073709551615") ==
                     std::string::npos,
             "64-bit fields were emitted as JSON numbers") &&
       ok;

  DecodeOptions filtered;
  filtered.trace_id = 42;
  const std::string filtered_json =
      ExportPerfettoJson(records, filtered);
  ok = Check(StrictJson(filtered_json).Valid() &&
                 CountOccurrences(filtered_json, "\"name\":") == 1u &&
                 filtered_json.find("\"ts\":2.000") !=
                     std::string::npos,
             "ExportPerfettoJson did not honor filter options") &&
       ok;

  TraceRecord unknown_phase = MakeInstantRecord();
  unknown_phase.phase = 99;
  const std::string unknown_json =
      ExportPerfettoJson({unknown_phase});
  ok = Check(StrictJson(unknown_json).Valid() &&
                 unknown_json.find("\"ph\":\"i\"") !=
                     std::string::npos &&
                 unknown_json.find("\"s\":\"t\"") !=
                     std::string::npos &&
                 unknown_json.find("\"phase\":\"99\"") !=
                     std::string::npos,
             "unknown phases mapped to instant JSON lacked scope") &&
       ok;
  ok = Check(ExportPerfettoJson({}) == "{\"traceEvents\":[]}",
             "empty Perfetto export was malformed") &&
       ok;
  return ok;
}

bool TestLargeTimestampExport() {
  TraceRecord above_double_precision = MakeMaxRecord();
  above_double_precision.timestamp_ns = UINT64_C(9007199254740993);
  TraceRecord max_timestamp = MakeMaxRecord();
  max_timestamp.timestamp_ns = UINT64_MAX;

  const std::string json =
      ExportPerfettoJson({above_double_precision, max_timestamp});
  bool ok = Check(StrictJson(json).Valid(),
                  "large-timestamp Perfetto JSON was invalid");
  ok = Check(json.find("\"ts\":9007199254740.993") !=
                 std::string::npos &&
                 json.find(
                     "\"timestamp_ns\":\"9007199254740993\"") !=
                     std::string::npos,
             "timestamp above 2^53 was not exported exactly") &&
       ok;
  ok = Check(json.find("\"ts\":18446744073709551.615") !=
                 std::string::npos &&
                 json.find(
                     "\"timestamp_ns\":\"18446744073709551615\"") !=
                     std::string::npos,
             "UINT64_MAX timestamp was not exported exactly") &&
       ok;
  ok = Check(json.find("\"ts\":9007199254740993") ==
                 std::string::npos &&
                 json.find("\"ts\":18446744073709551615") ==
                     std::string::npos,
             "nanoseconds were emitted directly as JSON ts values") &&
       ok;
  return ok;
}

bool TestCliEndToEnd(const std::string& cli_binary) {
  TempFile input;
  if (!Check(!input.path().empty() &&
                 !cli_binary.empty(),
             "CLI test setup failed")) {
    return false;
  }
  const std::vector<TraceRecord> records{
      MakeMaxRecord(), MakeMiddleRecord(), MakeInstantRecord()};
  bool ok = Check(WriteTraceFile(input.path(), records, 8),
                  "failed to write CLI trace fixture");
  if (!ok) {
    return false;
  }

  const std::string special_event =
      std::string("ev\"ent\\") + '\n' + '\t' + '\x01' + '\x1f';
  const std::string special_module =
      std::string("mod\"ule\\") + '\t' + '\x1f';
  ProcessResult result = RunCommand(
      cli_binary,
      {input.path(),
       "--event-name",
       "7=" + special_event,
       "--module-name",
       "9=" + special_module,
       "--trace-id",
       "18446744073709551615",
       "--min-ts-ns",
       "1000",
       "--max-ts-ns",
       "3000"});
  ok = Check(result.started && result.exited_normally &&
                 result.exit_code == 0 &&
                 result.stderr_text.empty(),
             "te_trace_dump stdout invocation failed") &&
       ok;
  ok = Check(StrictJson(result.stdout_text).Valid() &&
                 CountOccurrences(result.stdout_text, "\"name\":") == 2u &&
                 result.stdout_text.find(
                     "\"name\":\"" + EscapeJsonString(special_event) +
                     "\"") != std::string::npos &&
                 result.stdout_text.find(
                     "\"cat\":\"" + EscapeJsonString(special_module) +
                     "\"") != std::string::npos &&
                 result.stdout_text.find(
                     "\"trace_id\":\"18446744073709551615\"") !=
                     std::string::npos &&
                 result.stdout_text.find(
                     "\"sequence\":\"18446744073709551615\"") !=
                     std::string::npos &&
                 result.stdout_text.find("\"ts\":2.000") ==
                     std::string::npos,
             "te_trace_dump stdout JSON or filters were incorrect") &&
       ok;

  TempFile output;
  if (!Check(!output.path().empty(),
             "CLI output path creation failed")) {
    return false;
  }
  result = RunCommand(
      cli_binary,
      {"--input", input.path(), "--output", output.path()});
  std::string output_text;
  ok = Check(result.started && result.exited_normally &&
                 result.exit_code == 0 &&
                 result.stdout_text.empty() &&
                 result.stderr_text.empty() &&
                 ReadFile(output.path(), output_text),
             "te_trace_dump file output invocation failed") &&
       ok;
  ok = Check(StrictJson(output_text).Valid() &&
                 CountOccurrences(output_text, "\"name\":") == 3u,
             "te_trace_dump output file was not valid full JSON") &&
       ok;

  result = RunCommand(
      cli_binary, {input.path(), "--module-id", "4"});
  ok = Check(result.started && result.exited_normally &&
                 result.exit_code == 0 &&
                 result.stderr_text.empty() &&
                 StrictJson(result.stdout_text).Valid() &&
                 CountOccurrences(result.stdout_text, "\"name\":") == 1u &&
                 result.stdout_text.find("\"ts\":2.000") !=
                     std::string::npos &&
                 result.stdout_text.find("\"module_id\":\"4\"") !=
                     std::string::npos,
             "te_trace_dump --module-id filter was incorrect") &&
       ok;

  result = RunCommand(cli_binary, {"--help"});
  ok = Check(result.exited_normally && result.exit_code == 0 &&
                 result.stdout_text.find("Usage: te_trace_dump") !=
                     std::string::npos &&
                 result.stderr_text.empty(),
             "te_trace_dump --help failed") &&
       ok;

  result = RunCommand(cli_binary, {"--unknown-option"});
  ok = Check(result.exited_normally && result.exit_code != 0 &&
                 result.stdout_text.empty() &&
                 !result.stderr_text.empty(),
             "te_trace_dump accepted an unknown option") &&
       ok;

  result = RunCommand(cli_binary, {"--trace-id"});
  ok = Check(result.exited_normally && result.exit_code != 0 &&
                 result.stdout_text.empty() &&
                 result.stderr_text.find("missing value") !=
                     std::string::npos,
             "te_trace_dump accepted a missing option value") &&
       ok;

  const std::vector<std::vector<std::string>> invalid_trace_id_args{
      {input.path(), "--trace-id", "-1"},
      {input.path(), "--trace-id", "18446744073709551616"},
      {input.path(), "--trace-id", "123abc"},
      {input.path(), "--trace-id="}};
  for (const std::vector<std::string>& arguments :
       invalid_trace_id_args) {
    result = RunCommand(cli_binary, arguments);
    ok = Check(result.started && result.exited_normally &&
                   result.exit_code == 2 &&
                   result.stdout_text.empty() &&
                   result.stderr_text.find(
                       "invalid numeric value for --trace-id") !=
                       std::string::npos,
               "te_trace_dump accepted an invalid trace ID") &&
         ok;
  }

  result = RunCommand(
      cli_binary, {input.path(), "--module-id", "256"});
  ok = Check(result.exited_normally && result.exit_code != 0 &&
                 result.stderr_text.find("invalid module ID") !=
                     std::string::npos,
             "te_trace_dump accepted an out-of-range module ID") &&
       ok;

  const std::vector<std::pair<std::string, std::string>>
      invalid_name_overrides{
          {"--event-name", "7"},
          {"--event-name", "65536=event"},
          {"--module-name", "9"},
          {"--module-name", "256=module"}};
  for (const auto& invalid_override : invalid_name_overrides) {
    result = RunCommand(
        cli_binary,
        {input.path(), invalid_override.first, invalid_override.second});
    ok = Check(
             result.started && result.exited_normally &&
                 result.exit_code == 2 &&
                 result.stdout_text.empty() &&
                 result.stderr_text.find(
                     "invalid " + invalid_override.first + " override") !=
                     std::string::npos,
             "te_trace_dump accepted an invalid name override") &&
         ok;
  }

  result = RunCommand(
      cli_binary, {input.path(), input.path()});
  ok = Check(result.started && result.exited_normally &&
                 result.exit_code == 2 &&
                 result.stdout_text.empty() &&
                 result.stderr_text.find("multiple input files") !=
                     std::string::npos,
             "te_trace_dump accepted multiple input files") &&
       ok;

  const std::string unwritable_output =
      input.path() + "/output.json";
  result = RunCommand(
      cli_binary, {input.path(), "--output", unwritable_output});
  ok = Check(result.started && result.exited_normally &&
                 result.exit_code == 1 &&
                 result.stdout_text.empty() &&
                 result.stderr_text.find("cannot open output") !=
                     std::string::npos,
             "te_trace_dump did not report an unwritable output path") &&
       ok;

  TempFile damaged;
  if (!Check(!damaged.path().empty(),
             "CLI damaged trace path creation failed")) {
    return false;
  }
  bool damaged_ok =
      Check(WriteTraceFile(damaged.path(), records, 4),
            "failed to write damaged CLI trace fixture");
  const std::uint64_t corrupt_timestamp =
      UINT64_C(0xDEADBEEF12345678);
  const std::uint64_t corrupt_offset =
      sizeof(FileHeader) + sizeof(te::tracing::RingSlot) +
      offsetof(te::tracing::RingSlot, record) +
      offsetof(TraceRecord, timestamp_ns);
  const std::uint64_t torn_offset =
      sizeof(FileHeader) + 2u * sizeof(te::tracing::RingSlot) +
      offsetof(te::tracing::RingSlot, slot_gen);
  const std::uint64_t odd_generation = 7;
  damaged_ok =
      Check(PatchFile(damaged.path(),
                      corrupt_offset,
                      &corrupt_timestamp,
                      sizeof(corrupt_timestamp)) &&
                PatchFile(damaged.path(),
                          torn_offset,
                          &odd_generation,
                          sizeof(odd_generation)),
            "failed to damage CLI trace slots") &&
      damaged_ok;
  ok = damaged_ok && ok;
  if (damaged_ok) {
    result = RunCommand(cli_binary, {damaged.path()});
    ok = Check(result.started && result.exited_normally &&
                   result.exit_code == 0 &&
                   StrictJson(result.stdout_text).Valid() &&
                   CountOccurrences(result.stdout_text, "\"name\":") ==
                       1u &&
                   result.stdout_text.find("\"ts\":1.000") !=
                       std::string::npos &&
                   result.stderr_text.find(
                       "skipped empty=0 torn=1 corrupt=1") !=
                       std::string::npos,
               "te_trace_dump did not warn about torn/corrupt slots") &&
           ok;
  }

  TempFile missing_input;
  if (!Check(!missing_input.path().empty(),
             "CLI missing input path creation failed")) {
    return false;
  }
  result = RunCommand(cli_binary, {missing_input.path()});
  ok = Check(result.exited_normally && result.exit_code != 0 &&
                 result.stderr_text.find("failed to open") !=
                     std::string::npos,
             "te_trace_dump did not diagnose a missing input file") &&
       ok;
  return ok;
}

}  // namespace

int main(int argc, char** argv) {
  const std::string cli_binary = argc > 1 ? argv[1] : "";
  bool ok = true;
  ok = TestJsonEscaping() && ok;
  ok = TestMatchesPredicates() && ok;
  ok = TestDecodeFileAndFilters() && ok;
  ok = TestTornAndCorruptStatsForwarding() && ok;
  ok = TestPerfettoExport() && ok;
  ok = TestLargeTimestampExport() && ok;
  ok = TestCliEndToEnd(cli_binary) && ok;
  if (!ok) {
    std::fprintf(stderr, "F3.2 decoder tests failed\n");
    return 1;
  }
  return 0;
}
