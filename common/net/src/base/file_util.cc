#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "te/net/base/file_util.h"

#include <cstddef>
#include <cstdio>
#include <stdio.h>
#include <sys/types.h>

namespace te::net::file_util {

AppendFile::AppendFile(const std::string& filename)
    : fp_(::fopen(filename.c_str(), "ae")), written_bytes_(0) {
  if (fp_ != nullptr &&
      std::setvbuf(fp_, buffer_, _IOFBF, sizeof(buffer_)) != 0) {
    (void)::fclose(fp_);
    fp_ = nullptr;
  }
}

AppendFile::~AppendFile() {
  if (fp_ != nullptr) {
    (void)::fclose(fp_);
  }
}

void AppendFile::Append(const char* logline, std::size_t len) {
  if (fp_ == nullptr || logline == nullptr || len == 0) {
    return;
  }

  std::size_t written = 0;
  while (written < len) {
    const std::size_t count =
        ::fwrite_unlocked(logline + written, 1, len - written, fp_);
    written += count;
    written_bytes_ += static_cast<off_t>(count);
    if (count == 0) {
      if (::ferror(fp_) != 0) {
        ::clearerr(fp_);
      }
      break;
    }
  }
}

void AppendFile::Flush() {
  if (fp_ != nullptr) {
    (void)::fflush(fp_);
  }
}

}  // namespace te::net::file_util
