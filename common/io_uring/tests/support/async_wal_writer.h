#ifndef TE_IO_URING_TESTS_SUPPORT_ASYNC_WAL_WRITER_H_
#define TE_IO_URING_TESTS_SUPPORT_ASYNC_WAL_WRITER_H_

// Header-only demo component built on te::io_uring. It batches checksummed
// records into a single write linked (IOSQE_IO_LINK) with fdatasync and
// explicitly loops over short writes instead of relying on link semantics.
//
// Framed record layout (little-endian):
//   uint32_t payload_len
//   uint32_t checksum    (FNV-1a 32-bit over payload bytes)
//   uint8_t  payload[payload_len]

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "te/io_uring/cqe.h"
#include "te/io_uring/io_ring.h"
#include "te/io_uring/ops_file.h"
#include "te/io_uring/sqe.h"
#include "te/io_uring/status.h"

namespace te::io_uring {

inline constexpr std::size_t kWalHeaderSize = 8;
inline constexpr std::uint32_t kWalMaxPayload =
    static_cast<std::uint32_t>(0x7FFFFFFFU);

inline std::uint32_t WalChecksum(const void* data, std::size_t len) noexcept {
  const auto* bytes = static_cast<const std::uint8_t*>(data);
  std::uint32_t hash = 2166136261U;
  for (std::size_t i = 0; i < len; ++i) {
    hash ^= bytes[i];
    hash *= 16777619U;
  }
  return hash;
}

struct WalRecord {
  std::uint32_t declared_len = 0;
  std::uint32_t checksum = 0;
  std::vector<std::uint8_t> payload;
};

inline StatusOr<std::vector<WalRecord>> ReadAndVerifyWal(
    const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    return Status::Error(StatusCode::kIoError,
                         "failed to open WAL file for read: " + path);
  }
  std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(in)),
                                  std::istreambuf_iterator<char>());
  if (in.bad()) {
    return Status::Error(StatusCode::kIoError,
                         "failed to read WAL file: " + path);
  }

  auto read_le32 = [](const std::uint8_t* p) -> std::uint32_t {
    return static_cast<std::uint32_t>(p[0]) |
           (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) |
           (static_cast<std::uint32_t>(p[3]) << 24);
  };

  std::vector<WalRecord> records;
  std::size_t pos = 0;
  while (pos < bytes.size()) {
    if (bytes.size() - pos < kWalHeaderSize) {
      return Status::Error(StatusCode::kIoError,
                           "truncated WAL record header");
    }
    const std::uint32_t len = read_le32(bytes.data() + pos);
    const std::uint32_t checksum = read_le32(bytes.data() + pos + 4);
    pos += kWalHeaderSize;
    if (bytes.size() - pos < static_cast<std::size_t>(len)) {
      return Status::Error(StatusCode::kIoError,
                           "truncated WAL record payload");
    }
    WalRecord record;
    record.declared_len = len;
    record.checksum = checksum;
    record.payload.assign(
        bytes.begin() + static_cast<std::ptrdiff_t>(pos),
        bytes.begin() + static_cast<std::ptrdiff_t>(pos + len));
    const std::uint32_t actual =
        WalChecksum(record.payload.data(), record.payload.size());
    if (actual != checksum) {
      return Status::Error(StatusCode::kIoError, "WAL record checksum mismatch");
    }
    records.push_back(std::move(record));
    pos += len;
  }
  return records;
}

class AsyncWalWriter {
 public:
  // Optional deterministic fault/short-write injection for tests.
  // - max_write_chunk: caps the write length requested per PrepWrite SQE
  //   (0 = unlimited).
  // - write_result_filter: observes a write CQE `res` and returns the value
  //   the writer should process instead (e.g. simulate a short write).
  // - sync_result_filter: same for the linked/standalone fdatasync CQE.
  struct WriteHooks {
    std::uint32_t max_write_chunk = 0;
    std::function<std::int32_t(std::int32_t)> write_result_filter;
    std::function<std::int32_t(std::int32_t)> sync_result_filter;
  };

  struct Options {
    std::uint32_t ring_entries = 64;
    WriteHooks hooks;
  };

  struct Stats {
    std::uint64_t write_cqes = 0;
    std::uint64_t sync_cqes = 0;
    std::uint64_t partial_writes = 0;
    std::uint64_t canceled_sync_cqes = 0;
    std::uint64_t transient_retries = 0;
  };

  static StatusOr<std::unique_ptr<AsyncWalWriter>> Open(
      const std::string& path);
  static StatusOr<std::unique_ptr<AsyncWalWriter>> Open(const std::string& path,
                                                        Options options);

  ~AsyncWalWriter() noexcept {
    if (fd_ >= 0) {
      ::close(fd_);
    }
  }

  AsyncWalWriter(const AsyncWalWriter&) = delete;
  AsyncWalWriter& operator=(const AsyncWalWriter&) = delete;

  Status Append(const void* data, std::size_t len) {
    if (len > kWalMaxPayload) {
      return Status::InvalidArgument("WAL record payload exceeds uint32 range");
    }
    if (len > 0 && data == nullptr) {
      return Status::InvalidArgument("WAL record payload is null");
    }
    if (batch_.size() > batch_.max_size() - kWalHeaderSize - len) {
      return Status::Error(StatusCode::kResourceExhausted,
                           "WAL batch buffer size overflow");
    }

    const std::uint32_t checksum = WalChecksum(data, len);
    const std::size_t header_pos = batch_.size();
    batch_.resize(header_pos + kWalHeaderSize + len);
    std::uint8_t* header = batch_.data() + header_pos;
    const std::uint32_t len32 = static_cast<std::uint32_t>(len);
    header[0] = static_cast<std::uint8_t>(len32 & 0xFFU);
    header[1] = static_cast<std::uint8_t>((len32 >> 8) & 0xFFU);
    header[2] = static_cast<std::uint8_t>((len32 >> 16) & 0xFFU);
    header[3] = static_cast<std::uint8_t>((len32 >> 24) & 0xFFU);
    header[4] = static_cast<std::uint8_t>(checksum & 0xFFU);
    header[5] = static_cast<std::uint8_t>((checksum >> 8) & 0xFFU);
    header[6] = static_cast<std::uint8_t>((checksum >> 16) & 0xFFU);
    header[7] = static_cast<std::uint8_t>((checksum >> 24) & 0xFFU);
    if (len > 0) {
      std::memcpy(header + kWalHeaderSize, data, len);
    }
    return Status::Ok();
  }

  Status Append(std::string_view payload) {
    return Append(payload.data(), payload.size());
  }

  Status Flush() {
    if (poisoned_) {
      return Status::Error(
          StatusCode::kIoError,
          "WAL writer is poisoned by unreaped io_uring completions");
    }
    if (batch_.empty()) {
      if (!needs_sync_) {
        return Status::Ok();
      }
      const Status sync = RunFdatasync();
      if (sync.ok()) {
        needs_sync_ = false;
      }
      return sync;
    }
    const std::size_t len = batch_.size();
    std::size_t committed = 0;
    const Status status =
        WriteAndFdatasync(batch_.data(), len, offset_, &committed);
    offset_ += static_cast<std::uint64_t>(committed);
    if (status.ok()) {
      batch_.clear();
      needs_sync_ = false;
    } else {
      if (committed > 0) {
        batch_.erase(
            batch_.begin(),
            batch_.begin() + static_cast<std::ptrdiff_t>(committed));
      }
      if (committed == len) {
        needs_sync_ = true;
      }
    }
    return status;
  }

  std::size_t PendingBytes() const noexcept { return batch_.size(); }
  std::uint64_t Offset() const noexcept { return offset_; }
  bool needs_sync() const noexcept { return needs_sync_; }
  const Stats& stats() const noexcept { return stats_; }
  int fd() const noexcept { return fd_; }

 private:
  AsyncWalWriter(std::unique_ptr<IoUring> ring, int fd, Options options)
      : ring_(std::move(ring)),
        fd_(fd),
        options_(std::move(options)) {}

  static constexpr std::uint64_t kWriteUserData = 0x57414C5752495445ULL;
  static constexpr std::uint64_t kSyncUserData = 0x57414C53594E4331ULL;
  static constexpr std::uint64_t kNopUserData = 0x57414C4E4F503030ULL;
  static constexpr std::chrono::seconds kIoTimeout{10};

  static bool IsTransient(std::int32_t res) noexcept {
    return res == -EINTR || res == -EAGAIN;
  }

  static Status ErrnoStatus(int err, const char* what) {
    return Status::Error(StatusCode::kIoError, what, err);
  }

  std::int32_t ApplyWriteFilter(std::int32_t actual) const {
    if (options_.hooks.write_result_filter) {
      return options_.hooks.write_result_filter(actual);
    }
    return actual;
  }

  std::int32_t ApplySyncFilter(std::int32_t actual) const {
    if (options_.hooks.sync_result_filter) {
      return options_.hooks.sync_result_filter(actual);
    }
    return actual;
  }

  Status ReapCqes(std::size_t expected, CqeView* out) {
    const auto deadline =
        std::chrono::steady_clock::now() + kIoTimeout;
    std::size_t collected = 0;
    while (collected < expected) {
      const auto now = std::chrono::steady_clock::now();
      if (now >= deadline) {
        poisoned_ = true;
        return Status::Error(StatusCode::kTimedOut,
                             "io_uring wait exceeded deadline");
      }
      const auto remaining =
          std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - now);
      const std::uint32_t need =
          static_cast<std::uint32_t>(expected - collected);
      auto submitted = ring_->SubmitAndWait(need, remaining);
      if (!submitted.ok()) {
        poisoned_ = true;
        return submitted.status();
      }
      CqeView buffer[4];
      const std::size_t max_take =
          std::min<std::size_t>(expected - collected, 4);
      const std::size_t count = ring_->PeekBatchCqe(buffer, max_take);
      if (count == 0) {
        poisoned_ = true;
        return Status::Error(StatusCode::kIoError,
                             "io_uring wait returned without CQEs");
      }
      for (std::size_t i = 0; i < count; ++i) {
        out[collected++] = buffer[i];
      }
      ring_->CqAdvance(count);
    }
    return Status::Ok();
  }

  Status RunFdatasync() {
    while (true) {
      Sqe* sync_sqe = ring_->GetSqe();
      if (sync_sqe == nullptr) {
        return Status::Error(StatusCode::kResourceExhausted,
                             "SQ ring full for fdatasync");
      }
      PrepFdatasync(sync_sqe, fd_, kSyncUserData);
      CqeView cqe;
      const Status reap = ReapCqes(1, &cqe);
      if (!reap.ok()) {
        return reap;
      }
      if (cqe.user_data() != kSyncUserData) {
        return Status::Error(StatusCode::kIoError,
                             "unexpected CQE user_data for fdatasync");
      }
      const std::int32_t sync_res = ApplySyncFilter(cqe.res());
      ++stats_.sync_cqes;
      if (sync_res == 0) {
        return Status::Ok();
      }
      if (sync_res == -ECANCELED) {
        ++stats_.canceled_sync_cqes;
        continue;
      }
      if (IsTransient(sync_res)) {
        ++stats_.transient_retries;
        continue;
      }
      if (sync_res > 0) {
        return Status::Error(StatusCode::kIoError,
                             "fdatasync returned positive result");
      }
      return ErrnoStatus(-sync_res, "fdatasync failed");
    }
  }

  Status WriteAndFdatasync(const std::uint8_t* data, std::size_t len,
                           std::uint64_t base_offset,
                           std::size_t* committed_out) {
    std::size_t committed = 0;
    *committed_out = 0;

    while (true) {
      const std::size_t remaining = len - committed;

      if (remaining == 0) {
        // Previous chunk wrote fully but its fdatasync failed transiently.
        *committed_out = committed;
        return RunFdatasync();
      }

      std::size_t chunk_size =
          std::min<std::size_t>(remaining, kWalMaxPayload);
      if (options_.hooks.max_write_chunk != 0) {
        chunk_size = std::min<std::size_t>(
            chunk_size, options_.hooks.max_write_chunk);
      }
      const std::uint32_t chunk = static_cast<std::uint32_t>(chunk_size);
      const std::int32_t expected = static_cast<std::int32_t>(chunk);

      Sqe* write_sqe = ring_->GetSqe();
      if (write_sqe == nullptr) {
        *committed_out = committed;
        return Status::Error(StatusCode::kResourceExhausted,
                             "SQ ring full for write");
      }
      Sqe* sync_sqe = ring_->GetSqe();
      if (sync_sqe == nullptr) {
        PrepNop(write_sqe, kNopUserData);
        CqeView dummy;
        (void)ReapCqes(1, &dummy);
        *committed_out = committed;
        return Status::Error(StatusCode::kResourceExhausted,
                             "SQ ring cannot hold write+sync pair");
      }

      PrepWrite(write_sqe, fd_, data + committed, chunk,
                base_offset + static_cast<std::uint64_t>(committed),
                kWriteUserData);
      write_sqe->flags |= ToSqeFlagBits(SqeFlag::kIoLink);
      PrepFdatasync(sync_sqe, fd_, kSyncUserData);

      CqeView cqes[2];
      const Status reap = ReapCqes(2, cqes);
      if (!reap.ok()) {
        *committed_out = committed;
        return reap;
      }

      CqeView write_cqe;
      CqeView sync_cqe;
      bool have_write = false;
      bool have_sync = false;
      for (const CqeView& cqe : cqes) {
        if (cqe.user_data() == kWriteUserData && !have_write) {
          write_cqe = cqe;
          have_write = true;
        } else if (cqe.user_data() == kSyncUserData && !have_sync) {
          sync_cqe = cqe;
          have_sync = true;
        } else {
          *committed_out = committed;
          return Status::Error(StatusCode::kIoError,
                               "unexpected CQE user_data in write+sync pair");
        }
      }
      if (!have_write || !have_sync) {
        *committed_out = committed;
        return Status::Error(StatusCode::kIoError,
                             "incomplete write+sync CQE pair");
      }

      const std::int32_t write_res = ApplyWriteFilter(write_cqe.res());
      const std::int32_t sync_res = ApplySyncFilter(sync_cqe.res());
      ++stats_.write_cqes;
      ++stats_.sync_cqes;

      if (write_res < 0) {
        if (IsTransient(write_res)) {
          ++stats_.transient_retries;
          continue;
        }
        *committed_out = committed;
        return ErrnoStatus(-write_res, "write failed");
      }
      if (write_res == 0) {
        *committed_out = committed;
        return Status::Error(
            StatusCode::kIoError,
            "write returned 0 bytes while payload remained");
      }
      if (write_res > expected) {
        *committed_out = committed;
        return Status::Error(StatusCode::kIoError,
                             "write reported more bytes than requested");
      }

      if (write_res < expected) {
        ++stats_.partial_writes;
        committed += static_cast<std::size_t>(write_res);

        // Linux 6.8 cancels the linked fdatasync with -ECANCELED on a short
        // write; swallow it and resubmit the remaining bytes linked with a
        // fresh fdatasync. Some kernels let the linked fdatasync run; both
        // outcomes are handled here.
        if (sync_res == -ECANCELED) {
          ++stats_.canceled_sync_cqes;
        } else if (sync_res == 0) {
          // Linked fdatasync already completed; remaining bytes still need a
          // fresh linked fdatasync after resubmission.
        } else if (IsTransient(sync_res)) {
          ++stats_.transient_retries;
        } else {
          *committed_out = committed;
          if (sync_res > 0) {
            return Status::Error(
                StatusCode::kIoError,
                "fdatasync returned positive result after short write");
          }
          return ErrnoStatus(-sync_res,
                             "fdatasync failed after short write");
        }
        continue;
      }

      committed += static_cast<std::size_t>(chunk);
      if (sync_res == 0) {
        if (committed == len) {
          *committed_out = committed;
          return Status::Ok();
        }
        continue;
      }
      if (sync_res == -ECANCELED) {
        // Unexpected after a full write; retry fdatasync (or the next linked
        // chunk write, which carries its own fdatasync).
        ++stats_.canceled_sync_cqes;
        continue;
      }
      if (IsTransient(sync_res)) {
        ++stats_.transient_retries;
        continue;
      }
      *committed_out = committed;
      if (sync_res > 0) {
        return Status::Error(StatusCode::kIoError,
                             "fdatasync returned positive result");
      }
      return ErrnoStatus(-sync_res, "fdatasync failed");
    }
  }

  std::unique_ptr<IoUring> ring_;
  int fd_ = -1;
  Options options_;
  std::vector<std::uint8_t> batch_;
  std::uint64_t offset_ = 0;
  bool needs_sync_ = false;
  bool poisoned_ = false;
  Stats stats_;
};

inline StatusOr<std::unique_ptr<AsyncWalWriter>> AsyncWalWriter::Open(
    const std::string& path) {
  return Open(path, Options{});
}

inline StatusOr<std::unique_ptr<AsyncWalWriter>> AsyncWalWriter::Open(
    const std::string& path, Options options) {
  if (path.empty()) {
    return Status::InvalidArgument("WAL path must not be empty");
  }
  if (options.ring_entries < 2) {
    return Status::InvalidArgument("ring_entries must be at least 2");
  }

  RingOptions ring_options;
  ring_options.entries = options.ring_entries;
  auto ring_result = IoUring::Create(ring_options);
  if (!ring_result.ok()) {
    return ring_result.status();
  }

  const std::uint32_t sq_entries = (*ring_result)->sq_entries();
  const std::uint32_t usable =
      sq_entries -
      ((*ring_result)->has_ext_arg()
           ? 0U
           : (sq_entries > 1 ? 1U : 0U));
  if (usable < 2) {
    return Status::InvalidArgument(
        "io_uring ring must provide at least 2 usable SQ entries");
  }

  struct ScopedFd {
    int fd = -1;
    ~ScopedFd() {
      if (fd >= 0) {
        ::close(fd);
      }
    }
  };
  ScopedFd fd;
  fd.fd = ::open(path.c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0644);
  if (fd.fd < 0) {
    return Status::Error(StatusCode::kIoError,
                         "failed to open WAL file: " + path, errno);
  }

  std::unique_ptr<AsyncWalWriter> writer;
  writer.reset(new AsyncWalWriter(std::move(*ring_result), fd.fd,
                                  std::move(options)));
  fd.fd = -1;
  return writer;
}

}  // namespace te::io_uring

#endif  // TE_IO_URING_TESTS_SUPPORT_ASYNC_WAL_WRITER_H_
