#pragma once

#include "te/net/base/noncopyable.h"

#include <cstddef>
#include <stdio.h>
#include <string>
#include <sys/types.h>

namespace te::net::file_util {

class AppendFile : public NonCopyable {
 public:
  explicit AppendFile(const std::string& filename);
  ~AppendFile();

  void Append(const char* logline, std::size_t len);
  void Flush();

  off_t WrittenBytes() const noexcept { return written_bytes_; }
  bool IsOpen() const noexcept { return fp_ != nullptr; }

 private:
  FILE* fp_;
  char buffer_[64 * 1024];
  off_t written_bytes_;
};

}  // namespace te::net::file_util
