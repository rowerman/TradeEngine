#pragma once

#include "te/net/base/file_util.h"
#include "te/net/base/noncopyable.h"

#include <memory>
#include <mutex>
#include <string>
#include <sys/types.h>
#include <time.h>

namespace te::net {

class LogFile : public NonCopyable {
 public:
  LogFile(std::string basename,
          off_t roll_size,
          bool thread_safe = true,
          int flush_interval = 3,
          int check_every_n = 1024);
  ~LogFile() = default;

  void Append(const char* logline, int len);
  void Flush();
  bool RollFile();

 private:
  static constexpr time_t kRollPerSeconds_ = 86400;

  void AppendUnlocked(const char* logline, int len);
  bool RollFileUnlocked();

  std::string basename_;
  off_t roll_size_;
  int flush_interval_;
  int check_every_n_;
  std::unique_ptr<std::mutex> mutex_;
  std::unique_ptr<file_util::AppendFile> file_;
  time_t start_of_period_;
  time_t last_roll_sec_;
  time_t last_flush_;
  unsigned int same_second_sequence_;
  int append_count_;
};

}  // namespace te::net
