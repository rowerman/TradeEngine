#include "te/net/base/current_thread.h"
#include "te/net/base/log_stream.h"
#include "te/net/base/logging.h"
#include "te/net/base/timestamp.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cinttypes>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <limits>
#include <mutex>
#include <string>
#include <string_view>
#include <sys/types.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

#define CHECK(expression) Check((expression), #expression, __LINE__)

namespace {

int failures = 0;

void Check(bool condition, const char* expression, int line) {
  if (!condition) {
    std::cerr << "line " << line << ": check failed: " << expression << '\n';
    ++failures;
  }
}

bool ExpectStringEqual(const std::string& actual, const std::string& expected,
                       const char* label) {
  if (actual == expected) {
    return true;
  }
  std::cerr << label << ": expected \"" << expected << "\", got \"" << actual
            << "\"\n";
  return false;
}

std::mutex g_output_mutex;
std::string g_output;
int g_flush_calls = 0;

void CaptureOutput(const char* msg, int len) {
  if (msg == nullptr || len <= 0) {
    return;
  }
  std::lock_guard<std::mutex> lock(g_output_mutex);
  g_output.append(msg, static_cast<size_t>(len));
}

void AlternateCaptureOutput(const char* msg, int len) {
  CaptureOutput(msg, len);
}

void CaptureFlush() {
  std::lock_guard<std::mutex> lock(g_output_mutex);
  ++g_flush_calls;
}

void AlternateCaptureFlush() { CaptureFlush(); }

std::string TakeOutput() {
  std::lock_guard<std::mutex> lock(g_output_mutex);
  std::string output;
  output.swap(g_output);
  return output;
}

void ResetCapture() {
  std::lock_guard<std::mutex> lock(g_output_mutex);
  g_output.clear();
  g_flush_calls = 0;
}

void RestoreLoggerDefaults() {
  te::net::SetOutput(nullptr);
  te::net::SetFlush(nullptr);
  te::net::SetLogLevel(te::net::Logger::kInfo);
}

size_t CountOccurrences(const std::string& haystack,
                        const std::string& needle) {
  size_t count = 0;
  size_t position = 0;
  while ((position = haystack.find(needle, position)) != std::string::npos) {
    ++count;
    position += needle.size();
  }
  return count;
}

template <typename T>
std::string StreamValue(const T& value) {
  te::net::LogStream stream;
  stream << value;
  return stream.GetBuffer().ToString();
}

std::string ExpectedDouble(double value) {
  char buffer[64];
  std::snprintf(buffer, sizeof(buffer), "%.12g", value);
  return buffer;
}

void TestFixedBuffer() {
  using te::net::FixedBuffer;

  CHECK(te::net::kSmallBuffer == 4000);
  CHECK(te::net::kLargeBuffer == 4000 * 1000);

  FixedBuffer<te::net::kSmallBuffer> buffer;
  CHECK(buffer.Length() == 0);
  CHECK(buffer.Avail() == te::net::kSmallBuffer);
  CHECK(buffer.Current() == buffer.Data());
  CHECK(buffer.ToString().empty());
  CHECK(buffer.ToStringView().empty());

  buffer.Append("hello", 5);
  CHECK(buffer.Length() == 5);
  CHECK(buffer.Avail() == te::net::kSmallBuffer - 5);
  CHECK(buffer.Current() == buffer.Data() + 5);
  CHECK(ExpectStringEqual(buffer.ToString(), "hello", "FixedBuffer append"));
  const std::string_view view = buffer.ToStringView();
  CHECK(view.data() == buffer.Data());
  CHECK(view.size() == 5);
  CHECK(view == "hello");

  buffer.Reset();
  CHECK(buffer.Length() == 0);
  CHECK(buffer.Avail() == te::net::kSmallBuffer);
  CHECK(buffer.Current() == buffer.Data());

  const std::string exact(te::net::kSmallBuffer, 'x');
  buffer.Append(exact.data(), exact.size());
  CHECK(buffer.Length() == te::net::kSmallBuffer);
  CHECK(buffer.Avail() == 0);
  CHECK(buffer.Current() == buffer.Data() + te::net::kSmallBuffer);

  FixedBuffer<8> small;
  const char payload[] = "abcdefghij";
  small.Append(payload, sizeof(payload) - 1);
  CHECK(small.Length() == 8);
  CHECK(small.Avail() == 0);
  CHECK(std::memcmp(small.Data(), "abcdefgh", 8) == 0);
  small.Append("z", 1);
  CHECK(small.Length() == 8);

  small.Reset();
  small.Append("abc", 3);
  const std::string_view small_view = small.ToStringView();
  CHECK(small_view.data() == small.Data());
  CHECK(small_view == "abc");

  small.Reset();
  small.Add(3);
  CHECK(small.Length() == 3);
  CHECK(small.Avail() == 5);
  CHECK(small.Current() == small.Data() + 3);

  small.Append("45678", 5);
  small.Bzero();
  CHECK(small.Length() == 8);
  CHECK(std::all_of(small.Data(), small.Data() + 8,
                    [](char value) { return value == '\0'; }));

  small.Reset();
  small.Add(9);
  CHECK(small.Length() == 8);
  CHECK(small.Avail() == 0);
  CHECK(small.Current() == small.Data() + 8);

  small.Reset();
  small.Append(nullptr, 4);
  small.Append("ignored", 0);
  CHECK(small.Length() == 0);
}

void TestLogStream() {
  using te::net::LogStream;

  CHECK(ExpectStringEqual(StreamValue(true), "1", "LogStream bool true"));
  CHECK(ExpectStringEqual(StreamValue(false), "0", "LogStream bool false"));

  CHECK(ExpectStringEqual(
      StreamValue(std::numeric_limits<short>::min()),
      std::to_string(std::numeric_limits<short>::min()),
      "LogStream short min"));
  CHECK(ExpectStringEqual(
      StreamValue(std::numeric_limits<short>::max()),
      std::to_string(std::numeric_limits<short>::max()),
      "LogStream short max"));
  CHECK(ExpectStringEqual(
      StreamValue(std::numeric_limits<unsigned short>::max()),
      std::to_string(std::numeric_limits<unsigned short>::max()),
      "LogStream unsigned short max"));
  CHECK(ExpectStringEqual(
      StreamValue(std::numeric_limits<int>::min()),
      std::to_string(std::numeric_limits<int>::min()),
      "LogStream int min"));
  CHECK(ExpectStringEqual(
      StreamValue(std::numeric_limits<int>::max()),
      std::to_string(std::numeric_limits<int>::max()),
      "LogStream int max"));
  CHECK(ExpectStringEqual(
      StreamValue(std::numeric_limits<unsigned int>::max()),
      std::to_string(std::numeric_limits<unsigned int>::max()),
      "LogStream unsigned int max"));
  CHECK(ExpectStringEqual(
      StreamValue(std::numeric_limits<long>::min()),
      std::to_string(std::numeric_limits<long>::min()),
      "LogStream long min"));
  CHECK(ExpectStringEqual(
      StreamValue(std::numeric_limits<long>::max()),
      std::to_string(std::numeric_limits<long>::max()),
      "LogStream long max"));
  CHECK(ExpectStringEqual(
      StreamValue(std::numeric_limits<unsigned long>::max()),
      std::to_string(std::numeric_limits<unsigned long>::max()),
      "LogStream unsigned long max"));
  CHECK(ExpectStringEqual(
      StreamValue(std::numeric_limits<long long>::min()),
      "-9223372036854775808", "LogStream int64 min"));
  CHECK(ExpectStringEqual(
      StreamValue(std::numeric_limits<long long>::max()),
      "9223372036854775807", "LogStream int64 max"));
  CHECK(ExpectStringEqual(
      StreamValue(std::numeric_limits<unsigned long long>::max()),
      "18446744073709551615", "LogStream uint64 max"));
  CHECK(ExpectStringEqual(StreamValue(0), "0", "LogStream int zero"));
  CHECK(ExpectStringEqual(StreamValue(0U), "0", "LogStream uint zero"));
  CHECK(ExpectStringEqual(StreamValue(0LL), "0", "LogStream int64 zero"));
  CHECK(ExpectStringEqual(StreamValue(0ULL), "0", "LogStream uint64 zero"));

  const float float_value = 1.23456789F;
  const double double_value = -123456.789012345;
  CHECK(ExpectStringEqual(StreamValue(float_value),
                          ExpectedDouble(static_cast<double>(float_value)),
                          "LogStream float"));
  CHECK(ExpectStringEqual(StreamValue(double_value),
                          ExpectedDouble(double_value), "LogStream double"));

  int object = 0;
  const void* const pointer = &object;
  char pointer_buffer[32];
  std::snprintf(pointer_buffer, sizeof(pointer_buffer), "0x%" PRIxPTR,
                reinterpret_cast<std::uintptr_t>(pointer));
  CHECK(ExpectStringEqual(StreamValue(pointer), pointer_buffer,
                          "LogStream pointer"));
  const void* const null_void_pointer = nullptr;
  CHECK(ExpectStringEqual(StreamValue(null_void_pointer), "0x0",
                          "LogStream null void pointer"));

  CHECK(ExpectStringEqual(StreamValue('A'), "A", "LogStream char"));
  const std::string null_char = StreamValue('\0');
  CHECK(null_char.size() == 1);
  CHECK(null_char[0] == '\0');

  CHECK(ExpectStringEqual(StreamValue("text"), "text", "LogStream c string"));
  const char* const null_c_string = nullptr;
  CHECK(ExpectStringEqual(StreamValue(null_c_string), "(null)",
                          "LogStream null c string"));

  const unsigned char bytes[] = {'A', 'B', 'C', '\0'};
  CHECK(ExpectStringEqual(StreamValue(bytes), "ABC",
                          "LogStream unsigned char string"));
  const unsigned char* const null_unsigned = nullptr;
  CHECK(ExpectStringEqual(StreamValue(null_unsigned), "(null)",
                          "LogStream null unsigned string"));

  const std::string embedded("a\0b", 3);
  const std::string streamed_string = StreamValue(embedded);
  CHECK(streamed_string.size() == 3);
  CHECK(std::memcmp(streamed_string.data(), embedded.data(), 3) == 0);

  const std::string backing = "view-value";
  const std::string_view view(backing.data(), backing.size());
  CHECK(ExpectStringEqual(StreamValue(view), "view-value",
                          "LogStream string_view"));
  CHECK(ExpectStringEqual(StreamValue(std::string_view{}), "",
                          "LogStream default string_view"));
  const std::string oversized_view_backing(te::net::kSmallBuffer + 17, 'v');
  const std::string_view oversized_view(oversized_view_backing);
  CHECK(ExpectStringEqual(
      StreamValue(oversized_view),
      std::string(static_cast<std::size_t>(te::net::kSmallBuffer), 'v'),
      "LogStream oversized string_view"));

  LogStream source;
  source << "buffer-value";
  LogStream target;
  target << source.GetBuffer();
  CHECK(ExpectStringEqual(target.GetBuffer().ToString(), "buffer-value",
                          "LogStream FixedBuffer"));

  LogStream self_append;
  self_append << "self-value";
  self_append << self_append.GetBuffer();
  CHECK(ExpectStringEqual(self_append.GetBuffer().ToString(), "self-value",
                          "LogStream self append"));

  target.ResetBuffer();
  target << "prefix";
  CHECK(target.GetBuffer().Length() == 6);
  CHECK(ExpectStringEqual(target.GetBuffer().ToString(), "prefix",
                          "LogStream ResetBuffer"));

  LogStream truncating;
  const std::string prefix(te::net::kSmallBuffer - 5, 'a');
  truncating.Append(prefix.data(), static_cast<int>(prefix.size()));
  truncating.Append("XY", -1);
  truncating.Append(nullptr, 3);
  truncating << "bcdefg";
  CHECK(truncating.GetBuffer().Length() == te::net::kSmallBuffer);
  CHECK(truncating.GetBuffer().Avail() == 0);
  CHECK(std::memcmp(truncating.GetBuffer().Data(), prefix.data(),
                    prefix.size()) == 0);
  CHECK(std::memcmp(truncating.GetBuffer().Data() + prefix.size(), "bcdef",
                    5) == 0);
  CHECK(truncating.GetBuffer().Data()[te::net::kSmallBuffer - 1] == 'f');
}

void TestLoggerFilteringAndFormat() {
  using te::net::Logger;

  te::net::SetOutput(&CaptureOutput);
  te::net::SetFlush(&CaptureFlush);
  te::net::SetLogLevel(Logger::kTrace);
  ResetCapture();

  const std::string time_before =
      te::net::Timestamp::Now().ToFormattedString();
  const int info_line = __LINE__ + 1;
  LOG_INFO << "info-body";
  const std::string time_after =
      te::net::Timestamp::Now().ToFormattedString();
  LOG_TRACE << "trace-body";
  LOG_DEBUG << "debug-body";
  LOG_WARN << "warn-body";
  LOG_ERROR << "error-body";

  std::string output = TakeOutput();
  CHECK(output.size() >= 24);
  if (output.size() >= 24) {
    const std::string timestamp = output.substr(0, 24);
    CHECK(timestamp >= time_before);
    CHECK(timestamp <= time_after);
    CHECK(output.find(" " + std::string(te::net::current_thread::TidString()) +
                      " INFO info-body - logging_test.cc:" +
                      std::to_string(info_line) + "\n") != std::string::npos);
  }
  CHECK(output.find(" TRACE trace-body - logging_test.cc:") !=
        std::string::npos);
  CHECK(output.find(" DEBUG debug-body - logging_test.cc:") !=
        std::string::npos);
  CHECK(output.find(" WARN warn-body - logging_test.cc:") !=
        std::string::npos);
  CHECK(output.find(" ERROR error-body - logging_test.cc:") !=
        std::string::npos);

  te::net::SetLogLevel(Logger::kInfo);
  ResetCapture();
  LOG_TRACE << "filtered-trace";
  LOG_DEBUG << "filtered-debug";
  LOG_INFO << "kept-info";
  LOG_WARN << "kept-warn";
  LOG_ERROR << "kept-error";
  output = TakeOutput();
  CHECK(output.find("filtered-trace") == std::string::npos);
  CHECK(output.find("filtered-debug") == std::string::npos);
  CHECK(output.find("kept-info") != std::string::npos);
  CHECK(output.find("kept-warn") != std::string::npos);
  CHECK(output.find("kept-error") != std::string::npos);

  te::net::SetLogLevel(Logger::kWarn);
  ResetCapture();
  LOG_TRACE << "filtered-trace";
  LOG_DEBUG << "filtered-debug";
  LOG_INFO << "filtered-info";
  LOG_WARN << "kept-warn";
  LOG_ERROR << "kept-error";
  output = TakeOutput();
  CHECK(output.find("filtered-trace") == std::string::npos);
  CHECK(output.find("filtered-debug") == std::string::npos);
  CHECK(output.find("filtered-info") == std::string::npos);
  CHECK(output.find("kept-warn") != std::string::npos);
  CHECK(output.find("kept-error") != std::string::npos);
}

void TestDefaultLoggerLevel() {
  using te::net::Logger;

  te::net::SetOutput(&CaptureOutput);
  te::net::SetFlush(&CaptureFlush);
  te::net::SetLogLevel(Logger::kTrace);
  ResetCapture();

  const int info_line = __LINE__ + 1;
  te::net::Logger(te::net::SourceFile(__FILE__), info_line);
  const std::string output = TakeOutput();
  CHECK(output.find(" INFO ") != std::string::npos);
  CHECK(output.find(" - logging_test.cc:" + std::to_string(info_line) + "\n") !=
        std::string::npos);

  te::net::SetLogLevel(Logger::kFatal);
  ResetCapture();
  te::net::Logger(te::net::SourceFile(__FILE__), __LINE__);
  CHECK(TakeOutput().empty());
}

void TestDanglingElse() {
  using te::net::Logger;

  te::net::SetOutput(&CaptureOutput);
  te::net::SetFlush(&CaptureFlush);
  te::net::SetLogLevel(Logger::kTrace);
  ResetCapture();

  const bool condition = false;
  if (condition) LOG_INFO << "if-body"; else LOG_INFO << "else-body";

  const std::string output = TakeOutput();
  CHECK(output.find("if-body") == std::string::npos);
  CHECK(output.find("else-body") != std::string::npos);
  CHECK(CountOccurrences(output, "\n") == 1);
}

void TestSyserr() {
  using te::net::Logger;

  te::net::SetOutput(&CaptureOutput);
  te::net::SetFlush(&CaptureFlush);
  te::net::SetLogLevel(Logger::kError);
  ResetCapture();

  errno = ENOENT;
  const int syserr_line = __LINE__ + 1;
  LOG_SYSERR << "open failed";
  const std::string output = TakeOutput();
  const std::string expected_error = std::strerror(ENOENT);
  CHECK(output.find(" ERROR open failed: " + expected_error +
                    " - logging_test.cc:" + std::to_string(syserr_line) +
                    "\n") != std::string::npos);
  CHECK(ExpectStringEqual(te::net::strerror_tl(ENOENT), expected_error,
                          "strerror_tl"));

  te::net::SetLogLevel(Logger::kFatal);
  ResetCapture();
  errno = ENOENT;
  LOG_SYSERR << "suppressed-syserr";
  CHECK(TakeOutput().empty());
}

int g_pipe_write_fd = -1;

void PipeOutput(const char* msg, int len) {
  if (g_pipe_write_fd < 0 || msg == nullptr || len <= 0) {
    return;
  }
  const ssize_t written =
      ::write(g_pipe_write_fd, msg, static_cast<size_t>(len));
  (void)written;
}

void PipeFlush() {
  if (g_pipe_write_fd < 0) {
    return;
  }
  static constexpr char kMarker[] = "<FLUSH>";
  const ssize_t written =
      ::write(g_pipe_write_fd, kMarker, sizeof(kMarker) - 1);
  (void)written;
}

void TestFatalFlushAndAbort() {
  using te::net::Logger;

  int pipe_fds[2] = {-1, -1};
  const int pipe_result = ::pipe(pipe_fds);
  CHECK(pipe_result == 0);
  if (pipe_result != 0) {
    return;
  }

  const pid_t pid = ::fork();
  CHECK(pid >= 0);
  if (pid == 0) {
    ::close(pipe_fds[0]);
    g_pipe_write_fd = pipe_fds[1];
    te::net::SetLogLevel(Logger::kTrace);
    te::net::SetOutput(&PipeOutput);
    te::net::SetFlush(&PipeFlush);
    LOG_FATAL << "fatal-body";
    ::_exit(1);
  }

  ::close(pipe_fds[1]);
  std::string captured;
  if (pid > 0) {
    char buffer[256];
    for (;;) {
      const ssize_t bytes = ::read(pipe_fds[0], buffer, sizeof(buffer));
      if (bytes > 0) {
        captured.append(buffer, static_cast<size_t>(bytes));
      } else if (bytes == 0) {
        break;
      } else if (errno != EINTR) {
        break;
      }
    }
  }
  ::close(pipe_fds[0]);

  if (pid > 0) {
    int status = 0;
    CHECK(::waitpid(pid, &status, 0) == pid);
    CHECK(WIFSIGNALED(status));
    if (WIFSIGNALED(status)) {
      CHECK(WTERMSIG(status) == SIGABRT);
    }
  }

  CHECK(captured.find(" FATAL fatal-body - logging_test.cc:") !=
        std::string::npos);
  CHECK(captured.size() >= 7);
  if (captured.size() >= 7) {
    CHECK(captured.compare(captured.size() - 7, 7, "<FLUSH>") == 0);
  }
}

void TestMultiThreadedLogging() {
  using te::net::Logger;

  constexpr int kThreadCount = 4;
  constexpr int kLinesPerThread = 200;

  te::net::SetOutput(&CaptureOutput);
  te::net::SetFlush(&CaptureFlush);
  te::net::SetLogLevel(Logger::kDebug);
  ResetCapture();

  std::atomic<int> ready{0};
  std::atomic<bool> start{false};
  std::vector<std::thread> workers;
  workers.reserve(kThreadCount);

  for (int worker = 0; worker < kThreadCount; ++worker) {
    workers.emplace_back([&, worker]() {
      ready.fetch_add(1, std::memory_order_release);
      while (!start.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
      for (int sequence = 0; sequence < kLinesPerThread; ++sequence) {
        LOG_INFO << "worker " << worker << " seq " << sequence;
      }
    });
  }

  while (ready.load(std::memory_order_acquire) != kThreadCount) {
    std::this_thread::yield();
  }
  start.store(true, std::memory_order_release);

  for (int iteration = 0; iteration < 1000; ++iteration) {
    if ((iteration & 1) == 0) {
      te::net::SetOutput(&CaptureOutput);
      te::net::SetFlush(&CaptureFlush);
    } else {
      te::net::SetOutput(&AlternateCaptureOutput);
      te::net::SetFlush(&AlternateCaptureFlush);
    }
    std::this_thread::yield();
  }

  for (auto& worker : workers) {
    worker.join();
  }

  const std::string output = TakeOutput();
  size_t newline_count = 0;
  for (char value : output) {
    if (value == '\n') {
      ++newline_count;
    }
  }
  CHECK(newline_count ==
        static_cast<size_t>(kThreadCount * kLinesPerThread));
  for (int worker = 0; worker < kThreadCount; ++worker) {
    const std::string needle =
        " INFO worker " + std::to_string(worker) + " seq ";
    CHECK(CountOccurrences(output, needle) ==
          static_cast<size_t>(kLinesPerThread));
  }
}

}  // namespace

int main() {
  TestFixedBuffer();
  TestLogStream();
  TestLoggerFilteringAndFormat();
  TestDefaultLoggerLevel();
  TestDanglingElse();
  TestSyserr();
  TestFatalFlushAndAbort();
  TestMultiThreadedLogging();
  RestoreLoggerDefaults();

  if (failures != 0) {
    std::cerr << failures << " check(s) failed\n";
    return 1;
  }
  return 0;
}
