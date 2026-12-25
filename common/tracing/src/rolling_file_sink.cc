#include "rolling_file_sink.h"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <limits>
#include <string_view>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <utility>

namespace te::tracing::internal {
namespace {

bool FsyncNoInterrupt(int fd) noexcept {
  int result = 0;
  do {
    result = ::fsync(fd);
  } while (result < 0 && errno == EINTR);
  return result == 0;
}

bool FtruncateNoInterrupt(int fd, off_t length) noexcept {
  int result = 0;
  do {
    result = ::ftruncate(fd, length);
  } while (result < 0 && errno == EINTR);
  return result == 0;
}

}  // namespace

RollingFileSink::RollingFileSink(RollingFileConfig config)
    : config_(std::move(config)) {}

RollingFileSink::~RollingFileSink() {
  (void)Close();
}

bool RollingFileSink::Open() {
  if (fd_ >= 0 || !ValidConfig()) {
    return false;
  }

  struct stat directory_info {};
  if (::stat(config_.directory.c_str(), &directory_info) != 0 ||
      !S_ISDIR(directory_info.st_mode)) {
    return false;
  }

  segments_.clear();
  total_bytes_ = 0;
  next_segment_index_ = 1;
  current_segment_index_ = 0;
  segment_start_ns_ = 0;
  written_records_ = 0;
  deleted_segments_ = 0;
  current_has_records_ = false;

  bool ok = ScanExistingSegments() && EnforceQuota(0);
  if (ok) {
    ok = CreateNextSegment();
  }
  if (ok && !EnforceQuota(0)) {
    const std::string created_path = segments_.back().path;
    (void)CloseCurrent(false);
    (void)::unlink(created_path.c_str());
    ok = false;
  }
  if (!ok) {
    (void)CloseCurrent(false);
    segments_.clear();
    total_bytes_ = 0;
    next_segment_index_ = 1;
    current_segment_index_ = 0;
    segment_start_ns_ = 0;
    current_has_records_ = false;
    return false;
  }
  return true;
}

bool RollingFileSink::Write(const TraceRecord& record,
                            std::uint64_t now_ns) {
  if (fd_ < 0) {
    return false;
  }
  if (NeedsRotation(now_ns)) {
    if (current_has_records_) {
      if (!RollSegment(sizeof(TraceRecord))) {
        return false;
      }
    } else if (!EnforceQuota(sizeof(TraceRecord))) {
      return false;
    }
  }
  if (!WriteRecord(record)) {
    return false;
  }

  SegmentFile& active = segments_.back();
  active.bytes += sizeof(TraceRecord);
  total_bytes_ += sizeof(TraceRecord);
  ++written_records_;
  if (!current_has_records_) {
    segment_start_ns_ = now_ns;
    current_has_records_ = true;
  }
  return true;
}

bool RollingFileSink::Write(const TraceRecord& record) {
  return Write(record, record.timestamp_ns);
}

bool RollingFileSink::Rotate() {
  return RollSegment(0);
}

bool RollingFileSink::Flush() noexcept {
  return FlushDescriptor();
}

bool RollingFileSink::Close() noexcept {
  return CloseCurrent(true);
}

std::string RollingFileSink::CurrentSegmentPath() const {
  if (fd_ < 0 || segments_.empty() ||
      segments_.back().index != current_segment_index_) {
    return {};
  }
  return segments_.back().path;
}

std::size_t RollingFileSink::SegmentCount() const noexcept {
  return segments_.size();
}

std::size_t RollingFileSink::TotalBytes() const noexcept {
  return total_bytes_;
}

std::uint64_t RollingFileSink::WrittenRecords() const noexcept {
  return written_records_;
}

std::uint64_t RollingFileSink::DeletedSegments() const noexcept {
  return deleted_segments_;
}

std::vector<std::string> RollingFileSink::ListSegmentFiles() const {
  std::vector<std::string> paths;
  paths.reserve(segments_.size());
  for (const SegmentFile& segment : segments_) {
    paths.push_back(segment.path);
  }
  return paths;
}

bool RollingFileSink::ValidConfig() const noexcept {
  return !config_.directory.empty() && config_.max_files > 0 &&
         config_.max_total_bytes >= sizeof(TraceRecord) &&
         config_.max_segment_bytes >= sizeof(TraceRecord) &&
         config_.file_prefix.find('/') == std::string::npos &&
         config_.file_suffix.find('/') == std::string::npos;
}

bool RollingFileSink::ScanExistingSegments() {
  DIR* directory = ::opendir(config_.directory.c_str());
  if (directory == nullptr) {
    return false;
  }

  bool ok = true;
  while (ok) {
    errno = 0;
    struct dirent* entry = ::readdir(directory);
    if (entry == nullptr) {
      ok = errno == 0;
      break;
    }

    std::uint64_t index = 0;
    if (!ParseSegmentIndex(entry->d_name, index)) {
      continue;
    }

    const std::string path =
        SegmentPath(index);
    struct stat file_info {};
    if (::lstat(path.c_str(), &file_info) != 0) {
      ok = false;
      break;
    }
    if (!S_ISREG(file_info.st_mode)) {
      continue;
    }
    if (file_info.st_size < 0 ||
        static_cast<std::uintmax_t>(file_info.st_size) >
            std::numeric_limits<std::size_t>::max()) {
      ok = false;
      break;
    }

    const std::size_t bytes =
        static_cast<std::size_t>(file_info.st_size);
    if (bytes > std::numeric_limits<std::size_t>::max() -
                    total_bytes_) {
      ok = false;
      break;
    }
    total_bytes_ += bytes;
    segments_.push_back({index, bytes, path});
  }
  const int close_result = ::closedir(directory);
  if (close_result != 0) {
    ok = false;
  }
  if (!ok) {
    return false;
  }

  std::sort(
      segments_.begin(), segments_.end(),
      [](const SegmentFile& left, const SegmentFile& right) {
        return left.index < right.index;
      });
  if (!segments_.empty()) {
    const std::uint64_t highest = segments_.back().index;
    if (highest < std::numeric_limits<std::uint64_t>::max()) {
      next_segment_index_ = highest + 1;
    } else {
      next_segment_index_ = 0;
    }
  }
  return true;
}

bool RollingFileSink::ParseSegmentIndex(const char* name,
                                        std::uint64_t& index) const {
  if (name == nullptr) {
    return false;
  }
  const std::string_view text(name);
  const std::size_t fixed_size =
      config_.file_prefix.size() + config_.file_suffix.size();
  if (text.size() <= fixed_size ||
      text.size() - fixed_size < 4 ||
      text.compare(0, config_.file_prefix.size(),
                   config_.file_prefix) != 0 ||
      text.compare(text.size() - config_.file_suffix.size(),
                   config_.file_suffix.size(),
                   config_.file_suffix) != 0) {
    return false;
  }

  const std::size_t digit_begin = config_.file_prefix.size();
  const std::size_t digit_end =
      text.size() - config_.file_suffix.size();
  const std::string_view digits =
      text.substr(digit_begin, digit_end - digit_begin);
  if (digits.size() > 4 && digits.front() == '0') {
    return false;
  }

  std::uint64_t parsed = 0;
  for (const char character : digits) {
    if (character < '0' || character > '9') {
      return false;
    }
    const std::uint64_t digit =
        static_cast<std::uint64_t>(character - '0');
    if (parsed >
        (std::numeric_limits<std::uint64_t>::max() - digit) / 10) {
      return false;
    }
    parsed = parsed * 10 + digit;
  }
  if (parsed == 0) {
    return false;
  }
  index = parsed;
  return true;
}

std::string RollingFileSink::SegmentPath(
    std::uint64_t index) const {
  std::string digits = std::to_string(index);
  if (digits.size() < 4) {
    digits.insert(digits.begin(), 4 - digits.size(), '0');
  }

  std::string path = config_.directory;
  if (path.back() != '/') {
    path.push_back('/');
  }
  path += config_.file_prefix;
  path += digits;
  path += config_.file_suffix;
  return path;
}

bool RollingFileSink::CreateNextSegment() {
  if (next_segment_index_ == 0) {
    return false;
  }

  const std::uint64_t index = next_segment_index_;
  const std::string path = SegmentPath(index);
  const int fd = ::open(
      path.c_str(),
      O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (fd < 0) {
    return false;
  }

  segments_.push_back({index, 0, path});
  fd_ = fd;
  current_segment_index_ = index;
  current_has_records_ = false;
  segment_start_ns_ = 0;
  if (index == std::numeric_limits<std::uint64_t>::max()) {
    next_segment_index_ = 0;
  } else {
    next_segment_index_ = index + 1;
  }
  return true;
}

bool RollingFileSink::NeedsRotation(
    std::uint64_t now_ns) const noexcept {
  const std::size_t active_bytes =
      segments_.empty() ? 0 : segments_.back().bytes;
  if (active_bytes >
          config_.max_segment_bytes - sizeof(TraceRecord) ||
      total_bytes_ >
          config_.max_total_bytes - sizeof(TraceRecord)) {
    return true;
  }
  return config_.max_segment_age_ns > 0 && current_has_records_ &&
         now_ns >= segment_start_ns_ &&
         now_ns - segment_start_ns_ >= config_.max_segment_age_ns;
}

bool RollingFileSink::RollSegment(
    std::size_t bytes_to_reserve) {
  if (fd_ < 0 || !CloseCurrent(true) ||
      !CreateNextSegment()) {
    return false;
  }
  if (!EnforceQuota(bytes_to_reserve)) {
    (void)CloseCurrent(false);
    return false;
  }
  return true;
}

bool RollingFileSink::EnforceQuota(
    std::size_t bytes_to_reserve) noexcept {
  while (!segments_.empty()) {
    const bool too_many_files =
        segments_.size() > config_.max_files;
    const bool too_many_bytes =
        total_bytes_ > config_.max_total_bytes ||
        bytes_to_reserve >
            config_.max_total_bytes - total_bytes_;
    if (!too_many_files && !too_many_bytes) {
      return true;
    }

    const SegmentFile& oldest = segments_.front();
    if (segments_.size() == 1 &&
        fd_ >= 0 &&
        oldest.index == current_segment_index_) {
      return false;
    }
    if (::unlink(oldest.path.c_str()) != 0) {
      return false;
    }
    total_bytes_ -= oldest.bytes;
    ++deleted_segments_;
    segments_.erase(segments_.begin());
  }

  return !(total_bytes_ > config_.max_total_bytes ||
           bytes_to_reserve >
               config_.max_total_bytes - total_bytes_);
}

bool RollingFileSink::CloseCurrent(
    bool sync_if_configured) noexcept {
  if (fd_ < 0) {
    return true;
  }

  bool ok = true;
  if (sync_if_configured && config_.fsync_on_rotate) {
    ok = FsyncNoInterrupt(fd_);
  }
  const int fd = fd_;
  fd_ = -1;
  if (::close(fd) != 0) {
    ok = false;
  }
  current_segment_index_ = 0;
  current_has_records_ = false;
  segment_start_ns_ = 0;
  return ok;
}

bool RollingFileSink::FlushDescriptor() noexcept {
  return fd_ >= 0 && FsyncNoInterrupt(fd_);
}

bool RollingFileSink::WriteRecord(
    const TraceRecord& record) noexcept {
  const std::uint8_t* bytes =
      reinterpret_cast<const std::uint8_t*>(&record);
  std::size_t offset = 0;
  while (offset < sizeof(TraceRecord)) {
    const ssize_t result =
        ::write(fd_, bytes + offset,
                sizeof(TraceRecord) - offset);
    if (result > 0) {
      offset += static_cast<std::size_t>(result);
      continue;
    }
    if (result < 0 && errno == EINTR) {
      continue;
    }
    if (result == 0) {
      errno = EIO;
    }
    break;
  }
  if (offset == sizeof(TraceRecord)) {
    return true;
  }

  const std::size_t previous_bytes = segments_.back().bytes;
  const off_t previous_offset =
      static_cast<off_t>(previous_bytes);
  const bool rolled_back =
      FtruncateNoInterrupt(fd_, previous_offset) &&
      ::lseek(fd_, previous_offset, SEEK_SET) ==
          previous_offset;
  if (!rolled_back) {
    struct stat file_info {};
    if (::fstat(fd_, &file_info) == 0 &&
        file_info.st_size >= 0) {
      const std::size_t actual =
          static_cast<std::size_t>(file_info.st_size);
      if (actual > previous_bytes &&
          actual - previous_bytes <= sizeof(TraceRecord)) {
        const std::size_t added =
            actual - previous_bytes;
        segments_.back().bytes = actual;
        total_bytes_ += added;
      }
    }
    (void)CloseCurrent(false);
  }
  return false;
}

}  // namespace te::tracing::internal
