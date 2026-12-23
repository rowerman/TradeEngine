#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "te/net/base/log_file.h"

#include <cstddef>
#include <ctime>
#include <memory>
#include <mutex>
#include <stdio.h>
#include <string>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#include <utility>

namespace te::net {

LogFile::LogFile(std::string basename,
                 off_t roll_size,
                 bool thread_safe,
                 int flush_interval,
                 int check_every_n)
    : basename_(std::move(basename)),
      roll_size_(roll_size),
      flush_interval_(flush_interval),
      check_every_n_(check_every_n > 0 ? check_every_n : 1),
      mutex_(thread_safe ? std::make_unique<std::mutex>() : nullptr),
      file_(),
      start_of_period_(::time(nullptr) / kRollPerSeconds_ *
                       kRollPerSeconds_),
      last_roll_sec_(0),
      last_flush_(::time(nullptr)),
      same_second_sequence_(0),
      append_count_(0) {
  (void)RollFileUnlocked();
}

void LogFile::Append(const char* logline, int len) {
  if (mutex_ != nullptr) {
    std::lock_guard<std::mutex> lock(*mutex_);
    AppendUnlocked(logline, len);
    return;
  }
  AppendUnlocked(logline, len);
}

void LogFile::Flush() {
  if (mutex_ != nullptr) {
    std::lock_guard<std::mutex> lock(*mutex_);
    if (file_ != nullptr) {
      file_->Flush();
    }
    return;
  }
  if (file_ != nullptr) {
    file_->Flush();
  }
}

bool LogFile::RollFile() {
  if (mutex_ != nullptr) {
    std::lock_guard<std::mutex> lock(*mutex_);
    return RollFileUnlocked();
  }
  return RollFileUnlocked();
}

void LogFile::AppendUnlocked(const char* logline, int len) {
  if (logline == nullptr || len <= 0) {
    return;
  }
  if (file_ == nullptr && !RollFileUnlocked()) {
    return;
  }

  file_->Append(logline, static_cast<std::size_t>(len));
  if (file_->WrittenBytes() > roll_size_) {
    (void)RollFileUnlocked();
    return;
  }

  ++append_count_;
  if (append_count_ < check_every_n_) {
    return;
  }
  append_count_ = 0;

  const time_t now = ::time(nullptr);
  const time_t current_period =
      now / kRollPerSeconds_ * kRollPerSeconds_;
  if (current_period != start_of_period_) {
    (void)RollFileUnlocked();
    return;
  }

  if (now - last_flush_ >= flush_interval_) {
    last_flush_ = now;
    file_->Flush();
  }
}

bool LogFile::RollFileUnlocked() {
  const time_t now = ::time(nullptr);
  unsigned int sequence = 0;
  if (now == last_roll_sec_) {
    sequence = same_second_sequence_ + 1;
  }

  std::tm local_time{};
  char time_text[32] = {};
  if (::localtime_r(&now, &local_time) == nullptr ||
      ::strftime(time_text, sizeof(time_text), "%Y%m%d-%H%M%S",
                 &local_time) == 0) {
    ::snprintf(time_text, sizeof(time_text), "19700101-000000");
  }

  char hostname[256] = {};
  if (::gethostname(hostname, sizeof(hostname) - 1) != 0) {
    ::snprintf(hostname, sizeof(hostname), "unknown");
  }
  hostname[sizeof(hostname) - 1] = '\0';

  const std::string filename_base =
      basename_ + "." + time_text + "." + hostname + "." +
      std::to_string(static_cast<long long>(::getpid()));
  std::string filename;
  for (;;) {
    filename = filename_base;
    if (sequence > 0) {
      filename += "." + std::to_string(sequence);
    }
    filename += ".log";
    if (::access(filename.c_str(), F_OK) != 0) {
      break;
    }
    ++sequence;
  }

  auto new_file = std::make_unique<file_util::AppendFile>(filename);
  if (!new_file->IsOpen()) {
    return false;
  }

  file_ = std::move(new_file);
  start_of_period_ = now / kRollPerSeconds_ * kRollPerSeconds_;
  last_roll_sec_ = now;
  last_flush_ = now;
  same_second_sequence_ = sequence;
  append_count_ = 0;
  return true;
}

}  // namespace te::net
