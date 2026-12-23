#include "te/net/base/logging.h"

#include "te/net/base/current_thread.h"
#include "te/net/base/timestamp.h"

#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <type_traits>

namespace te::net {

namespace {

void DefaultOutput(const char* msg, int len) noexcept {
  if (msg != nullptr && len > 0) {
    (void)std::fwrite(msg, 1, static_cast<std::size_t>(len), stdout);
  }
}

void DefaultFlush() noexcept { (void)std::fflush(stdout); }

constexpr OutputFunc kDefaultOutput = &DefaultOutput;
constexpr FlushFunc kDefaultFlush = &DefaultFlush;

std::atomic<Logger::LogLevel> g_log_level{Logger::kInfo};
std::atomic<OutputFunc> g_output{kDefaultOutput};
std::atomic<FlushFunc> g_flush{kDefaultFlush};

const char* LogLevelName(Logger::LogLevel level) noexcept {
  switch (level) {
    case Logger::kTrace:
      return "TRACE";
    case Logger::kDebug:
      return "DEBUG";
    case Logger::kInfo:
      return "INFO";
    case Logger::kWarn:
      return "WARN";
    case Logger::kError:
      return "ERROR";
    case Logger::kFatal:
      return "FATAL";
    default:
      return "UNKNOWN";
  }
}

template <typename Result>
const char* HandleStrerrorResult(Result result, char* buffer) noexcept {
  (void)buffer;
  if constexpr (std::is_pointer_v<Result>) {
    return result != nullptr ? result : "Unknown error";
  } else {
    return result == 0 ? buffer : "Unknown error";
  }
}

}  // namespace

SourceFile::SourceFile(const char* filename) noexcept
    : data_(filename != nullptr ? filename : ""), size_(0) {
  const char* const slash = std::strrchr(data_, '/');
  if (slash != nullptr) {
    data_ = slash + 1;
  }
  size_ = static_cast<int>(std::strlen(data_));
}

Logger::Logger(SourceFile file, int line)
    : Logger(file, line, kInfo, nullptr) {}

Logger::Logger(SourceFile file, int line, LogLevel level)
    : Logger(file, line, level, nullptr) {}

Logger::Logger(SourceFile file, int line, LogLevel level, const char* sys_err)
    : stream_(),
      file_(file),
      line_(line),
      level_(level),
      sys_err_(sys_err),
      enabled_(level == kFatal || level >= GetLogLevel()) {
  if (enabled_) {
    stream_ << Timestamp::Now().ToFormattedString() << ' '
            << current_thread::TidString() << ' '
            << LogLevelName(level_) << ' ';
  }
}

Logger::Logger(SourceFile file, int line, bool to_abort)
    : Logger(file, line, to_abort ? kFatal : kInfo, nullptr) {}

Logger::~Logger() {
  if (!enabled_) {
    return;
  }

  if (sys_err_ != nullptr) {
    stream_ << ": " << sys_err_;
  }
  stream_ << " - ";
  stream_.Append(file_.Data(), file_.Size());
  stream_ << ':' << line_ << '\n';

  const OutputFunc output = g_output.load(std::memory_order_acquire);
  if (output != nullptr) {
    output(stream_.GetBuffer().Data(), stream_.GetBuffer().Length());
  }

  if (level_ == kFatal) {
    const FlushFunc flush = g_flush.load(std::memory_order_acquire);
    if (flush != nullptr) {
      flush();
    }
    std::abort();
  }
}

Logger::LogLevel Logger::GetLogLevel() noexcept { return te::net::GetLogLevel(); }

void Logger::SetLogLevel(LogLevel level) noexcept {
  te::net::SetLogLevel(level);
}

void Logger::SetOutput(OutputFunc output) noexcept {
  te::net::SetOutput(output);
}

void Logger::SetFlush(FlushFunc flush) noexcept { te::net::SetFlush(flush); }

Logger::LogLevel GetLogLevel() noexcept {
  return g_log_level.load(std::memory_order_acquire);
}

void SetLogLevel(Logger::LogLevel level) noexcept {
  g_log_level.store(level, std::memory_order_release);
}

void SetOutput(OutputFunc output) noexcept {
  g_output.store(output != nullptr ? output : kDefaultOutput,
                 std::memory_order_release);
}

void SetFlush(FlushFunc flush) noexcept {
  g_flush.store(flush != nullptr ? flush : kDefaultFlush,
                std::memory_order_release);
}

const char* strerror_tl(int saved_errno) noexcept {
  constexpr std::size_t kBufferSize = 1024;
  thread_local char buffer[kBufferSize];
  return HandleStrerrorResult(
      ::strerror_r(saved_errno, buffer, sizeof(buffer)), buffer);
}

}  // namespace te::net
