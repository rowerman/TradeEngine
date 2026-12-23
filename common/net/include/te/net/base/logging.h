#pragma once

#include "te/net/base/log_stream.h"
#include "te/net/base/noncopyable.h"

#include <cerrno>
#include <cstring>

namespace te::net {

class SourceFile {
 public:
  template <int N>
  SourceFile(const char (&filename)[N]) noexcept
      : data_(filename), size_(N - 1) {
    const char* const slash = std::strrchr(data_, '/');
    if (slash != nullptr) {
      data_ = slash + 1;
      size_ = static_cast<int>(std::strlen(data_));
    }
  }

  explicit SourceFile(const char* filename) noexcept;

  const char* Data() const noexcept { return data_; }
  int Size() const noexcept { return size_; }

 private:
  const char* data_;
  int size_;
};

using OutputFunc = void (*)(const char* msg, int len);
using FlushFunc = void (*)();

class Logger : public NonCopyable {
 public:
  enum LogLevel {
    kTrace,
    kDebug,
    kInfo,
    kWarn,
    kError,
    kFatal,
    kNumLogLevels
  };

  using SourceFile = te::net::SourceFile;
  using OutputFunc = te::net::OutputFunc;
  using FlushFunc = te::net::FlushFunc;

  Logger(SourceFile file, int line);
  Logger(SourceFile file, int line, LogLevel level);
  Logger(SourceFile file, int line, LogLevel level, const char* sys_err);
  Logger(SourceFile file, int line, bool to_abort);
  ~Logger();

  LogStream& Stream() noexcept { return stream_; }
  const LogStream& Stream() const noexcept { return stream_; }
  LogStream& stream() noexcept { return Stream(); }
  const LogStream& stream() const noexcept { return Stream(); }

  static LogLevel GetLogLevel() noexcept;
  static void SetLogLevel(LogLevel level) noexcept;
  static void SetOutput(OutputFunc output) noexcept;
  static void SetFlush(FlushFunc flush) noexcept;

 private:
  LogStream stream_;
  SourceFile file_;
  int line_;
  LogLevel level_;
  const char* sys_err_;
  bool enabled_;
};

Logger::LogLevel GetLogLevel() noexcept;
void SetLogLevel(Logger::LogLevel level) noexcept;
void SetOutput(OutputFunc output) noexcept;
void SetFlush(FlushFunc flush) noexcept;
const char* strerror_tl(int saved_errno) noexcept;

}  // namespace te::net

#define LOG_TRACE                                                         \
  for (bool te_net_internal_log_enabled =                                 \
           (te::net::GetLogLevel() <= te::net::Logger::kTrace);           \
       te_net_internal_log_enabled; te_net_internal_log_enabled = false)  \
    te::net::Logger(te::net::Logger::SourceFile(__FILE__), __LINE__,      \
                    te::net::Logger::kTrace)                              \
        .Stream()

#define LOG_DEBUG                                                         \
  for (bool te_net_internal_log_enabled =                                 \
           (te::net::GetLogLevel() <= te::net::Logger::kDebug);           \
       te_net_internal_log_enabled; te_net_internal_log_enabled = false)  \
    te::net::Logger(te::net::Logger::SourceFile(__FILE__), __LINE__,      \
                    te::net::Logger::kDebug)                              \
        .Stream()

#define LOG_INFO                                                          \
  for (bool te_net_internal_log_enabled =                                 \
           (te::net::GetLogLevel() <= te::net::Logger::kInfo);            \
       te_net_internal_log_enabled; te_net_internal_log_enabled = false)  \
    te::net::Logger(te::net::Logger::SourceFile(__FILE__), __LINE__,      \
                    te::net::Logger::kInfo)                               \
        .Stream()

#define LOG_WARN                                                          \
  for (bool te_net_internal_log_enabled =                                 \
           (te::net::GetLogLevel() <= te::net::Logger::kWarn);            \
       te_net_internal_log_enabled; te_net_internal_log_enabled = false)  \
    te::net::Logger(te::net::Logger::SourceFile(__FILE__), __LINE__,      \
                    te::net::Logger::kWarn)                               \
        .Stream()

#define LOG_ERROR                                                         \
  for (bool te_net_internal_log_enabled =                                 \
           (te::net::GetLogLevel() <= te::net::Logger::kError);           \
       te_net_internal_log_enabled; te_net_internal_log_enabled = false)  \
    te::net::Logger(te::net::Logger::SourceFile(__FILE__), __LINE__,      \
                    te::net::Logger::kError)                              \
        .Stream()

#define LOG_FATAL                                                         \
  for (bool te_net_internal_log_enabled = true;                           \
       te_net_internal_log_enabled; te_net_internal_log_enabled = false)  \
    te::net::Logger(te::net::Logger::SourceFile(__FILE__), __LINE__,      \
                    te::net::Logger::kFatal)                              \
        .Stream()

#define LOG_SYSERR                                                        \
  for (int te_net_internal_saved_errno = errno,                           \
           te_net_internal_log_enabled = 1;                               \
       te_net_internal_log_enabled != 0 &&                                \
       te::net::GetLogLevel() <= te::net::Logger::kError;                 \
       te_net_internal_log_enabled = 0)                                   \
    te::net::Logger(te::net::Logger::SourceFile(__FILE__), __LINE__,      \
                    te::net::Logger::kError,                              \
                    te::net::strerror_tl(te_net_internal_saved_errno))    \
        .Stream()

#define LOG_SYSFATAL                                                      \
  for (int te_net_internal_saved_errno = errno,                           \
           te_net_internal_log_enabled = 1;                               \
       te_net_internal_log_enabled != 0;                                  \
       te_net_internal_log_enabled = 0)                                   \
    te::net::Logger(te::net::Logger::SourceFile(__FILE__), __LINE__,      \
                    te::net::Logger::kFatal,                              \
                    te::net::strerror_tl(te_net_internal_saved_errno))    \
        .Stream()
