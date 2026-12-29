#include "raftkv/raft/snapshot_bundle.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <limits>
#include <set>
#include <string>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <utility>
#include <vector>

#include "raftkv/common/coding.h"
#include "raftkv/common/crc32.h"
#include "raftkv/common/mini_lz4.h"

namespace raftkv {
namespace {

namespace fs = std::filesystem;

inline constexpr char kBundleMagic[] = "RFTSNP01";
inline constexpr char kBundleFooter[] = "RFTSEND1";
inline constexpr uint32_t kBundleVersionV1 = 1;
inline constexpr uint32_t kBundleVersionV2 = 2;
inline constexpr size_t kBundleMagicSize = sizeof(kBundleMagic) - 1;
inline constexpr size_t kBundleFooterSize = sizeof(kBundleFooter) - 1;
inline constexpr uint32_t kMaxSnapshotPathSize = 4096;
inline constexpr uint32_t kMaxSnapshotFileCount = 1000000;
inline constexpr size_t kSnapshotChunkSize = 64 * 1024;
inline constexpr uint8_t kCodecNone = 0;
inline constexpr uint8_t kCodecMiniLz4 = 1;
inline constexpr int kMaxStagingAttempts = 64;

Status MakeIoError(const char* operation) {
  const int saved_errno = errno;
  return Status::IOError(
      std::string(operation) + ": " +
      std::strerror(saved_errno));
}

std::string ParentDirectory(const std::string& path) {
  const fs::path parent = fs::path(path).parent_path();
  return parent.empty() ? "." : parent.string();
}

Status SyncFd(int fd, const char* operation) {
  while (::fsync(fd) < 0) {
    if (errno == EINTR) {
      continue;
    }
    return MakeIoError(operation);
  }
  return Status::OK();
}

Status SyncDirectory(const std::string& directory) {
  const int fd =
      ::open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (fd < 0) {
    return MakeIoError("open snapshot directory");
  }
  Status status = SyncFd(fd, "fsync snapshot directory");
  const int close_result = ::close(fd);
  if (status.ok() && close_result < 0) {
    return MakeIoError("close snapshot directory");
  }
  return status;
}

Status WriteAll(int fd, const char* data, size_t size,
                const char* operation) {
  size_t written = 0;
  while (written < size) {
    const ssize_t result =
        ::write(fd, data + written, size - written);
    if (result > 0) {
      written += static_cast<size_t>(result);
      continue;
    }
    if (result < 0 && errno == EINTR) {
      continue;
    }
    return MakeIoError(operation);
  }
  return Status::OK();
}

Status ReadAtExact(int fd, char* data, size_t size,
                   uint64_t offset, const char* operation) {
  size_t read_size = 0;
  while (read_size < size) {
    const ssize_t result = ::pread(
        fd, data + read_size, size - read_size,
        static_cast<off_t>(offset + read_size));
    if (result > 0) {
      read_size += static_cast<size_t>(result);
      continue;
    }
    if (result < 0 && errno == EINTR) {
      continue;
    }
    if (result == 0) {
      return Status::Corruption(
          std::string(operation) + ": unexpected end of file");
    }
    return MakeIoError(operation);
  }
  return Status::OK();
}

std::string EncodeUint32(uint32_t value) {
  std::string encoded(sizeof(value), '\0');
  EncodeFixed32(encoded.data(), value);
  return encoded;
}

std::string EncodeUint64(uint64_t value) {
  std::string encoded(sizeof(value), '\0');
  EncodeFixed64(encoded.data(), value);
  return encoded;
}

bool IsSafeRelativePath(const std::string& path) {
  if (path.empty() || path.size() > kMaxSnapshotPathSize ||
      path.front() == '/' ||
      path.find('\0') != std::string::npos ||
      path.find('\\') != std::string::npos) {
    return false;
  }
  size_t begin = 0;
  while (begin <= path.size()) {
    const size_t end = path.find('/', begin);
    const size_t length =
        (end == std::string::npos ? path.size() : end) - begin;
    if (length == 0) {
      return false;
    }
    const std::string component = path.substr(begin, length);
    if (component == "." || component == "..") {
      return false;
    }
    if (end == std::string::npos) {
      break;
    }
    begin = end + 1;
  }
  return true;
}

bool ExpectedChunkCount(uint64_t file_size, uint32_t* count) {
  uint64_t expected = 0;
  if (file_size != 0) {
    expected = (file_size - 1) / kSnapshotChunkSize + 1;
  }
  if (expected > std::numeric_limits<uint32_t>::max()) {
    return false;
  }
  *count = static_cast<uint32_t>(expected);
  return true;
}

Status ReadSection(int fd, uint64_t* offset, uint64_t file_size,
                   char* output, size_t size,
                   const char* operation) {
  if (*offset > file_size ||
      static_cast<uint64_t>(size) > file_size - *offset) {
    return Status::Corruption(
        std::string(operation) + ": truncated snapshot bundle");
  }
  Status status =
      ReadAtExact(fd, output, size, *offset, operation);
  if (status.ok()) {
    *offset += static_cast<uint64_t>(size);
  }
  return status;
}

Status ReadUint8FromBundle(int fd, uint64_t* offset,
                           uint64_t file_size, uint8_t* value) {
  char encoded = 0;
  Status status = ReadSection(
      fd, offset, file_size, &encoded, sizeof(encoded),
      "read snapshot bundle byte");
  if (status.ok()) {
    *value = static_cast<uint8_t>(encoded);
  }
  return status;
}

Status ReadUint32FromBundle(int fd, uint64_t* offset,
                            uint64_t file_size, uint32_t* value) {
  char encoded[sizeof(uint32_t)];
  Status status = ReadSection(
      fd, offset, file_size, encoded, sizeof(encoded),
      "read snapshot bundle integer");
  if (status.ok()) {
    *value = DecodeFixed32(encoded);
  }
  return status;
}

Status ReadUint64FromBundle(int fd, uint64_t* offset,
                            uint64_t file_size, uint64_t* value) {
  char encoded[sizeof(uint64_t)];
  Status status = ReadSection(
      fd, offset, file_size, encoded, sizeof(encoded),
      "read snapshot bundle integer");
  if (status.ok()) {
    *value = DecodeFixed64(encoded);
  }
  return status;
}

Status WriteValue(int fd, const std::string& value) {
  return WriteAll(
      fd, value.data(), value.size(),
      "write snapshot bundle");
}

Status WriteUint8(int fd, uint8_t value) {
  const char byte = static_cast<char>(value);
  return WriteAll(fd, &byte, sizeof(byte), "write snapshot bundle");
}

Status WriteUint32(int fd, uint32_t value) {
  return WriteValue(fd, EncodeUint32(value));
}

Status WriteUint64(int fd, uint64_t value) {
  return WriteValue(fd, EncodeUint64(value));
}

// 仅用于兼容读取 v1：按旧格式整文件读入后计算 ISO-HDLC Crc32。
Status ComputeLegacyV1FileCrc32(int fd, uint64_t offset, uint64_t size,
                                uint32_t* crc) {
  if (crc == nullptr) {
    return Status::InvalidArgument("snapshot CRC output is null");
  }
  if (size > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
    return Status::Corruption("snapshot file is too large");
  }
  std::string data(static_cast<size_t>(size), '\0');
  Status status = data.empty()
                      ? Status::OK()
                      : ReadAtExact(
                            fd, data.data(), data.size(), offset,
                            "read snapshot bundle data");
  if (status.ok()) {
    *crc = Crc32(data.data(), data.size());
  }
  return status;
}

Status ReadBundleHeader(int fd, uint64_t file_size, uint64_t* offset,
                        uint32_t* version, uint32_t* file_count) {
  char magic[kBundleMagicSize];
  Status status = ReadSection(
      fd, offset, file_size, magic, sizeof(magic),
      "read snapshot bundle magic");
  if (!status.ok()) {
    return status;
  }
  if (std::memcmp(magic, kBundleMagic, sizeof(magic)) != 0) {
    return Status::Corruption("invalid snapshot bundle magic");
  }
  status = ReadUint32FromBundle(fd, offset, file_size, version);
  if (status.ok()) {
    status = ReadUint32FromBundle(fd, offset, file_size, file_count);
  }
  if (!status.ok()) {
    return status;
  }
  if ((*version != kBundleVersionV1 && *version != kBundleVersionV2) ||
      *file_count > kMaxSnapshotFileCount) {
    return Status::Corruption("invalid snapshot bundle header");
  }
  return Status::OK();
}

Status ValidateBundleFooter(int fd, uint64_t* offset,
                            uint64_t file_size) {
  char footer[kBundleFooterSize];
  Status status = ReadSection(
      fd, offset, file_size, footer, sizeof(footer),
      "read snapshot bundle footer");
  if (status.ok() &&
      std::memcmp(footer, kBundleFooter, sizeof(footer)) != 0) {
    status = Status::Corruption("invalid snapshot bundle footer");
  }
  if (status.ok() && *offset != file_size) {
    status = Status::Corruption("trailing snapshot bundle data");
  }
  return status;
}

// 读取并校验一个 v2 数据块；raw_data 指向复用缓冲中的未压缩字节。
Status ReadV2Chunk(int fd, uint64_t* offset, uint64_t file_size,
                   std::vector<char>* stored_buffer, std::string* decoded,
                   const char** raw_data, uint32_t* raw_size) {
  uint8_t codec = 0;
  uint32_t chunk_raw_size = 0;
  uint32_t stored_size = 0;
  Status status = ReadUint8FromBundle(fd, offset, file_size, &codec);
  if (status.ok()) {
    status = ReadUint32FromBundle(
        fd, offset, file_size, &chunk_raw_size);
  }
  if (status.ok()) {
    status = ReadUint32FromBundle(fd, offset, file_size, &stored_size);
  }
  if (!status.ok()) {
    return status;
  }
  if (codec != kCodecNone && codec != kCodecMiniLz4) {
    return Status::Corruption("invalid snapshot chunk codec");
  }
  // 固定块上限同时拦截解压炸弹声明的超大原始尺寸。
  if (chunk_raw_size == 0 || chunk_raw_size > kSnapshotChunkSize) {
    return Status::Corruption("invalid snapshot chunk raw size");
  }
  if (codec == kCodecNone) {
    if (stored_size != chunk_raw_size) {
      return Status::Corruption("invalid snapshot chunk stored size");
    }
  } else if (stored_size == 0 || stored_size >= chunk_raw_size) {
    return Status::Corruption("invalid snapshot chunk stored size");
  }
  if (stored_size > stored_buffer->size()) {
    return Status::Corruption("invalid snapshot chunk stored size");
  }
  status = ReadSection(
      fd, offset, file_size, stored_buffer->data(), stored_size,
      "read snapshot chunk data");
  if (!status.ok()) {
    return status;
  }
  uint32_t chunk_crc = 0;
  status = ReadUint32FromBundle(fd, offset, file_size, &chunk_crc);
  if (!status.ok()) {
    return status;
  }
  if (Crc32c(stored_buffer->data(), stored_size) != chunk_crc) {
    return Status::Corruption("snapshot chunk checksum mismatch");
  }
  if (codec == kCodecNone) {
    *raw_data = stored_buffer->data();
    *raw_size = chunk_raw_size;
    return Status::OK();
  }
  status = MiniLz4Decompress(
      Slice(stored_buffer->data(), stored_size), chunk_raw_size, decoded,
      kSnapshotChunkSize);
  if (!status.ok()) {
    return status;
  }
  if (decoded->size() != chunk_raw_size) {
    return Status::Corruption("snapshot chunk decompressed size mismatch");
  }
  *raw_data = decoded->data();
  *raw_size = chunk_raw_size;
  return Status::OK();
}

Status ValidateV1Body(int fd, uint64_t* offset, uint64_t file_size,
                      uint32_t file_count) {
  std::set<std::string> paths;
  for (uint32_t index = 0; index < file_count; ++index) {
    uint32_t path_size = 0;
    uint64_t data_size = 0;
    uint32_t checksum = 0;
    Status status =
        ReadUint32FromBundle(fd, offset, file_size, &path_size);
    if (!status.ok()) {
      return status;
    }
    if (path_size == 0 || path_size > kMaxSnapshotPathSize) {
      return Status::Corruption("invalid snapshot path size");
    }
    std::string path(path_size, '\0');
    status = ReadSection(
        fd, offset, file_size, path.data(), path.size(),
        "read snapshot path");
    if (!status.ok()) {
      return status;
    }
    if (!IsSafeRelativePath(path) || !paths.insert(path).second) {
      return Status::Corruption("invalid snapshot path");
    }
    status = ReadUint64FromBundle(fd, offset, file_size, &data_size);
    if (status.ok()) {
      status = ReadUint32FromBundle(fd, offset, file_size, &checksum);
    }
    if (!status.ok()) {
      return status;
    }
    if (data_size > file_size - std::min(file_size, *offset)) {
      return Status::Corruption("truncated snapshot file data");
    }
    uint32_t actual_checksum = 0;
    status = ComputeLegacyV1FileCrc32(
        fd, *offset, data_size, &actual_checksum);
    if (!status.ok()) {
      return status;
    }
    if (actual_checksum != checksum) {
      return Status::Corruption("snapshot file checksum mismatch");
    }
    *offset += data_size;
  }
  return Status::OK();
}

Status ValidateV2Body(int fd, uint64_t* offset, uint64_t file_size,
                      uint32_t file_count) {
  std::set<std::string> paths;
  std::vector<char> stored_buffer(kSnapshotChunkSize, '\0');
  std::string decoded;
  for (uint32_t index = 0; index < file_count; ++index) {
    uint32_t path_size = 0;
    Status status =
        ReadUint32FromBundle(fd, offset, file_size, &path_size);
    if (!status.ok()) {
      return status;
    }
    if (path_size == 0 || path_size > kMaxSnapshotPathSize) {
      return Status::Corruption("invalid snapshot path size");
    }
    std::string path(path_size, '\0');
    status = ReadSection(
        fd, offset, file_size, path.data(), path.size(),
        "read snapshot path");
    if (!status.ok()) {
      return status;
    }
    if (!IsSafeRelativePath(path) || !paths.insert(path).second) {
      return Status::Corruption("invalid snapshot path");
    }
    uint64_t original_size = 0;
    uint32_t chunk_count = 0;
    status = ReadUint64FromBundle(
        fd, offset, file_size, &original_size);
    if (status.ok()) {
      status = ReadUint32FromBundle(
          fd, offset, file_size, &chunk_count);
    }
    if (!status.ok()) {
      return status;
    }
    uint32_t expected_chunks = 0;
    if (!ExpectedChunkCount(original_size, &expected_chunks) ||
        chunk_count != expected_chunks) {
      return Status::Corruption("invalid snapshot chunk count");
    }
    uint64_t total_raw = 0;
    uint32_t file_crc = 0;
    for (uint32_t chunk_index = 0; chunk_index < chunk_count;
         ++chunk_index) {
      const char* raw_data = nullptr;
      uint32_t raw_size = 0;
      status = ReadV2Chunk(
          fd, offset, file_size, &stored_buffer, &decoded,
          &raw_data, &raw_size);
      if (!status.ok()) {
        return status;
      }
      if (total_raw > original_size ||
          raw_size > original_size - total_raw) {
        return Status::Corruption("snapshot file size mismatch");
      }
      file_crc = Crc32cExtend(file_crc, raw_data, raw_size);
      total_raw += raw_size;
    }
    if (total_raw != original_size) {
      return Status::Corruption("snapshot file size mismatch");
    }
    uint32_t expected_file_crc = 0;
    status = ReadUint32FromBundle(
        fd, offset, file_size, &expected_file_crc);
    if (!status.ok()) {
      return status;
    }
    if (file_crc != expected_file_crc) {
      return Status::Corruption("snapshot file checksum mismatch");
    }
  }
  return Status::OK();
}

std::string NormalizeDestination(const std::string& path) {
  std::string normalized = path;
  while (normalized.size() > 1 && normalized.back() == '/') {
    normalized.pop_back();
  }
  return normalized;
}

Status CreateStagingDirectory(const std::string& destination,
                              std::string* staging) {
  static std::atomic<uint64_t> counter{0};
  const std::string pid =
      std::to_string(static_cast<long long>(::getpid()));
  for (int attempt = 0; attempt < kMaxStagingAttempts; ++attempt) {
    const uint64_t sequence =
        counter.fetch_add(1, std::memory_order_relaxed);
    std::string candidate =
        destination + ".tmp." + pid + "." + std::to_string(sequence);
    if (::mkdir(candidate.c_str(), 0755) == 0) {
      *staging = std::move(candidate);
      return Status::OK();
    }
    if (errno == EEXIST) {
      continue;
    }
    return MakeIoError("create snapshot staging directory");
  }
  return Status::IOError(
      "create snapshot staging directory: attempts exhausted");
}

void CollectDirectoryChain(const std::string& staging, fs::path directory,
                           std::set<std::string>* directories) {
  while (!directory.empty()) {
    const std::string current = directory.string();
    directories->insert(current);
    if (current == staging) {
      break;
    }
    const fs::path parent = directory.parent_path();
    if (parent == directory) {
      break;
    }
    directory = parent;
  }
}

Status UnpackV1Body(int fd, uint64_t* offset, uint64_t file_size,
                    uint32_t file_count, const std::string& staging,
                    std::set<std::string>* directories) {
  std::set<std::string> paths;
  std::vector<char> buffer(kSnapshotChunkSize, '\0');
  for (uint32_t index = 0; index < file_count; ++index) {
    uint32_t path_size = 0;
    uint64_t data_size = 0;
    uint32_t ignored_checksum = 0;
    Status status =
        ReadUint32FromBundle(fd, offset, file_size, &path_size);
    if (!status.ok()) {
      return status;
    }
    if (path_size == 0 || path_size > kMaxSnapshotPathSize) {
      return Status::Corruption("invalid snapshot path size");
    }
    std::string relative(path_size, '\0');
    status = ReadSection(
        fd, offset, file_size, relative.data(), relative.size(),
        "read snapshot path");
    if (status.ok()) {
      status = ReadUint64FromBundle(
          fd, offset, file_size, &data_size);
    }
    if (status.ok()) {
      status = ReadUint32FromBundle(
          fd, offset, file_size, &ignored_checksum);
    }
    if (!status.ok()) {
      return status;
    }
    if (!IsSafeRelativePath(relative) ||
        !paths.insert(relative).second) {
      return Status::Corruption("invalid snapshot path");
    }
    if (data_size > file_size - std::min(file_size, *offset)) {
      return Status::Corruption("truncated snapshot file data");
    }
    const fs::path target = fs::path(staging) / relative;
    const fs::path parent = target.parent_path();
    std::error_code error;
    fs::create_directories(parent, error);
    if (error) {
      return Status::IOError(
          "create snapshot file directory: " + error.message());
    }
    CollectDirectoryChain(staging, parent, directories);
    const int output_fd = ::open(
        target.c_str(),
        O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    if (output_fd < 0) {
      return MakeIoError("create snapshot output file");
    }
    uint64_t remaining = data_size;
    while (remaining != 0 && status.ok()) {
      const size_t chunk = static_cast<size_t>(
          std::min<uint64_t>(remaining, buffer.size()));
      status = ReadSection(
          fd, offset, file_size, buffer.data(), chunk,
          "read snapshot data");
      if (status.ok()) {
        status = WriteAll(
            output_fd, buffer.data(), chunk,
            "write snapshot output file");
      }
      remaining -= chunk;
    }
    if (status.ok()) {
      status = SyncFd(output_fd, "fsync snapshot output file");
    }
    const int close_result = ::close(output_fd);
    if (status.ok() && close_result < 0) {
      status = MakeIoError("close snapshot output file");
    }
    if (!status.ok()) {
      return status;
    }
  }
  return Status::OK();
}

Status UnpackV2Body(int fd, uint64_t* offset, uint64_t file_size,
                    uint32_t file_count, const std::string& staging,
                    std::set<std::string>* directories) {
  std::set<std::string> paths;
  std::vector<char> stored_buffer(kSnapshotChunkSize, '\0');
  std::string decoded;
  for (uint32_t index = 0; index < file_count; ++index) {
    uint32_t path_size = 0;
    Status status =
        ReadUint32FromBundle(fd, offset, file_size, &path_size);
    if (!status.ok()) {
      return status;
    }
    if (path_size == 0 || path_size > kMaxSnapshotPathSize) {
      return Status::Corruption("invalid snapshot path size");
    }
    std::string relative(path_size, '\0');
    status = ReadSection(
        fd, offset, file_size, relative.data(), relative.size(),
        "read snapshot path");
    if (!status.ok()) {
      return status;
    }
    if (!IsSafeRelativePath(relative) ||
        !paths.insert(relative).second) {
      return Status::Corruption("invalid snapshot path");
    }
    uint64_t original_size = 0;
    uint32_t chunk_count = 0;
    status = ReadUint64FromBundle(
        fd, offset, file_size, &original_size);
    if (status.ok()) {
      status = ReadUint32FromBundle(
          fd, offset, file_size, &chunk_count);
    }
    if (!status.ok()) {
      return status;
    }
    uint32_t expected_chunks = 0;
    if (!ExpectedChunkCount(original_size, &expected_chunks) ||
        chunk_count != expected_chunks) {
      return Status::Corruption("invalid snapshot chunk count");
    }
    const fs::path target = fs::path(staging) / relative;
    const fs::path parent = target.parent_path();
    std::error_code error;
    fs::create_directories(parent, error);
    if (error) {
      return Status::IOError(
          "create snapshot file directory: " + error.message());
    }
    CollectDirectoryChain(staging, parent, directories);
    const int output_fd = ::open(
        target.c_str(),
        O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    if (output_fd < 0) {
      return MakeIoError("create snapshot output file");
    }
    uint64_t total_raw = 0;
    uint32_t file_crc = 0;
    status = Status::OK();
    for (uint32_t chunk_index = 0;
         chunk_index < chunk_count && status.ok(); ++chunk_index) {
      const char* raw_data = nullptr;
      uint32_t raw_size = 0;
      status = ReadV2Chunk(
          fd, offset, file_size, &stored_buffer, &decoded,
          &raw_data, &raw_size);
      if (!status.ok()) {
        break;
      }
      if (total_raw > original_size ||
          raw_size > original_size - total_raw) {
        status = Status::Corruption("snapshot file size mismatch");
        break;
      }
      file_crc = Crc32cExtend(file_crc, raw_data, raw_size);
      status = WriteAll(
          output_fd, raw_data, raw_size,
          "write snapshot output file");
      if (!status.ok()) {
        break;
      }
      total_raw += raw_size;
    }
    if (status.ok() && total_raw != original_size) {
      status = Status::Corruption("snapshot file size mismatch");
    }
    uint32_t expected_file_crc = 0;
    if (status.ok()) {
      status = ReadUint32FromBundle(
          fd, offset, file_size, &expected_file_crc);
    }
    if (status.ok() && file_crc != expected_file_crc) {
      status = Status::Corruption("snapshot file checksum mismatch");
    }
    if (status.ok()) {
      status = SyncFd(output_fd, "fsync snapshot output file");
    }
    const int close_result = ::close(output_fd);
    if (status.ok() && close_result < 0) {
      status = MakeIoError("close snapshot output file");
    }
    if (!status.ok()) {
      return status;
    }
  }
  return Status::OK();
}

}  // namespace

Status PackSnapshotDirectory(
    const std::string& source_directory,
    const std::string& bundle_path) {
  return PackSnapshotDirectory(
      source_directory, bundle_path, SnapshotBundleOptions());
}

Status PackSnapshotDirectory(
    const std::string& source_directory,
    const std::string& bundle_path,
    const SnapshotBundleOptions& options) {
  if (source_directory.empty() || bundle_path.empty()) {
    return Status::InvalidArgument(
        "snapshot source or bundle path is empty");
  }
  std::error_code error;
  if (!fs::is_directory(source_directory, error) || error) {
    return Status::InvalidArgument(
        "snapshot source is not a directory");
  }

  std::vector<fs::path> files;
  // 固定按相对路径排序，保证相同目录生成完全一致的 bundle。
  for (fs::recursive_directory_iterator iterator(
           source_directory, error), end;
       !error && iterator != end; iterator.increment(error)) {
    if (iterator->is_symlink()) {
      return Status::InvalidArgument(
          "snapshot contains a symbolic link");
    }
    if (iterator->is_directory()) {
      continue;
    }
    if (!iterator->is_regular_file()) {
      return Status::InvalidArgument(
          "snapshot contains a non-regular file");
    }
    files.push_back(iterator->path());
  }
  if (error) {
    return Status::IOError(
        "scan snapshot directory: " + error.message());
  }
  std::sort(files.begin(), files.end());
  if (files.size() > kMaxSnapshotFileCount) {
    return Status::InvalidArgument(
        "snapshot contains too many files");
  }

  const std::string temporary = bundle_path + ".tmp";
  const int target_fd = ::open(
      temporary.c_str(),
      O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
  if (target_fd < 0) {
    return MakeIoError("create snapshot bundle");
  }
  Status status = WriteAll(
      target_fd, kBundleMagic, kBundleMagicSize,
      "write snapshot bundle magic");
  if (status.ok()) {
    status = WriteUint32(target_fd, kBundleVersionV2);
  }
  if (status.ok()) {
    status = WriteUint32(
        target_fd, static_cast<uint32_t>(files.size()));
  }

  // 固定 64KB 复用缓冲，避免整文件读入内存。
  std::vector<char> buffer(kSnapshotChunkSize, '\0');
  std::string compressed;
  for (const fs::path& file : files) {
    if (!status.ok()) {
      break;
    }
    const fs::path relative_path =
        fs::relative(file, source_directory, error);
    if (error) {
      status = Status::IOError(
          "make snapshot relative path: " + error.message());
      break;
    }
    const std::string relative = relative_path.generic_string();
    if (!IsSafeRelativePath(relative)) {
      status = Status::Corruption("snapshot path is unsafe");
      break;
    }
    const int source_fd =
        ::open(file.c_str(), O_RDONLY | O_CLOEXEC);
    if (source_fd < 0) {
      status = MakeIoError("open snapshot state file");
      break;
    }
    struct stat file_stat {};
    if (::fstat(source_fd, &file_stat) < 0 || file_stat.st_size < 0) {
      status = MakeIoError("stat snapshot state file");
      ::close(source_fd);
      break;
    }
    const uint64_t file_size =
        static_cast<uint64_t>(file_stat.st_size);
    uint32_t chunk_count = 0;
    if (!ExpectedChunkCount(file_size, &chunk_count)) {
      status = Status::InvalidArgument("snapshot file is too large");
      ::close(source_fd);
      break;
    }
    status = WriteUint32(
        target_fd, static_cast<uint32_t>(relative.size()));
    if (status.ok()) {
      status = WriteAll(
          target_fd, relative.data(), relative.size(),
          "write snapshot path");
    }
    if (status.ok()) {
      status = WriteUint64(target_fd, file_size);
    }
    if (status.ok()) {
      status = WriteUint32(target_fd, chunk_count);
    }
    uint32_t file_crc = 0;
    uint64_t offset = 0;
    uint64_t remaining = file_size;
    while (status.ok() && remaining != 0) {
      const size_t chunk = static_cast<size_t>(
          std::min<uint64_t>(remaining, kSnapshotChunkSize));
      status = ReadAtExact(
          source_fd, buffer.data(), chunk, offset,
          "read snapshot state file");
      if (!status.ok()) {
        break;
      }
      file_crc = Crc32cExtend(file_crc, buffer.data(), chunk);
      const char* stored_data = buffer.data();
      size_t stored_size = chunk;
      uint8_t codec = kCodecNone;
      if (options.enable_compression) {
        bool is_compressed = false;
        status = MiniLz4CompressOrNone(
            Slice(buffer.data(), chunk), &compressed, &is_compressed,
            kSnapshotChunkSize);
        if (!status.ok()) {
          break;
        }
        if (is_compressed) {
          codec = kCodecMiniLz4;
          stored_data = compressed.data();
          stored_size = compressed.size();
        }
      }
      status = WriteUint8(target_fd, codec);
      if (status.ok()) {
        status = WriteUint32(
            target_fd, static_cast<uint32_t>(chunk));
      }
      if (status.ok()) {
        status = WriteUint32(
            target_fd, static_cast<uint32_t>(stored_size));
      }
      if (status.ok()) {
        status = WriteAll(
            target_fd, stored_data, stored_size,
            "write snapshot bundle data");
      }
      if (status.ok()) {
        status = WriteUint32(
            target_fd, Crc32c(stored_data, stored_size));
      }
      offset += chunk;
      remaining -= chunk;
    }
    if (status.ok()) {
      status = WriteUint32(target_fd, file_crc);
    }
    const int close_result = ::close(source_fd);
    if (status.ok() && close_result < 0) {
      status = MakeIoError("close snapshot state file");
    }
  }

  if (status.ok()) {
    status = WriteAll(
        target_fd, kBundleFooter, kBundleFooterSize,
        "write snapshot bundle footer");
  }
  if (status.ok()) {
    status = SyncFd(target_fd, "fsync snapshot bundle");
  }
  const int close_result = ::close(target_fd);
  if (status.ok() && close_result < 0) {
    status = MakeIoError("close snapshot bundle");
  }
  if (status.ok() &&
      ::rename(temporary.c_str(), bundle_path.c_str()) < 0) {
    status = MakeIoError("rename snapshot bundle");
  }
  if (!status.ok()) {
    ::unlink(temporary.c_str());
    return status;
  }
  return SyncDirectory(ParentDirectory(bundle_path));
}

Status ValidateSnapshotBundle(
    const std::string& bundle_path,
    uint64_t* serialized_size) {
  if (bundle_path.empty() || serialized_size == nullptr) {
    return Status::InvalidArgument(
        "snapshot bundle input is invalid");
  }
  const int fd = ::open(bundle_path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    return MakeIoError("open snapshot bundle");
  }
  struct stat file_stat {};
  if (::fstat(fd, &file_stat) < 0 || file_stat.st_size < 0) {
    const Status status = MakeIoError("stat snapshot bundle");
    ::close(fd);
    return status;
  }
  const uint64_t file_size =
      static_cast<uint64_t>(file_stat.st_size);
  uint64_t offset = 0;
  uint32_t version = 0;
  uint32_t file_count = 0;
  Status status = ReadBundleHeader(
      fd, file_size, &offset, &version, &file_count);
  if (status.ok()) {
    if (version == kBundleVersionV1) {
      status = ValidateV1Body(
          fd, &offset, file_size, file_count);
    } else {
      status = ValidateV2Body(
          fd, &offset, file_size, file_count);
    }
  }
  if (status.ok()) {
    status = ValidateBundleFooter(fd, &offset, file_size);
  }
  const int close_result = ::close(fd);
  if (status.ok() && close_result < 0) {
    status = MakeIoError("close snapshot bundle");
  }
  if (status.ok()) {
    *serialized_size = file_size;
  }
  return status;
}

Status UnpackSnapshotDirectory(
    const std::string& bundle_path,
    const std::string& destination_directory) {
  if (bundle_path.empty() || destination_directory.empty()) {
    return Status::InvalidArgument(
        "snapshot bundle or destination is empty");
  }
  const std::string destination =
      NormalizeDestination(destination_directory);
  const std::string base = fs::path(destination).filename().string();
  if (destination == "/" || base == "." || base == "..") {
    return Status::InvalidArgument(
        "snapshot destination is invalid");
  }
  std::error_code error;
  const fs::file_status dest_status =
      fs::symlink_status(destination, error);
  if (error == std::errc::no_such_file_or_directory) {
    error.clear();
  }
  if (error) {
    return Status::IOError(
        "check snapshot destination: " + error.message());
  }
  if (fs::exists(dest_status)) {
    if (!fs::is_directory(dest_status)) {
      return Status::InvalidArgument(
          "snapshot destination is not a directory");
    }
    if (!fs::is_empty(destination, error) || error) {
      return Status::InvalidArgument(
          "snapshot destination is not empty");
    }
  }

  const int fd = ::open(bundle_path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    return MakeIoError("open snapshot bundle");
  }
  struct stat file_stat {};
  if (::fstat(fd, &file_stat) < 0 || file_stat.st_size < 0) {
    const Status status = MakeIoError("stat snapshot bundle");
    ::close(fd);
    return status;
  }
  const uint64_t file_size =
      static_cast<uint64_t>(file_stat.st_size);
  uint64_t offset = 0;
  uint32_t version = 0;
  uint32_t file_count = 0;
  Status status = ReadBundleHeader(
      fd, file_size, &offset, &version, &file_count);
  if (status.ok() && version == kBundleVersionV1) {
    // 在已打开的 fd 上直接校验 v1，消除按路径重开的 TOCTOU。
    uint64_t validate_offset = offset;
    status = ValidateV1Body(
        fd, &validate_offset, file_size, file_count);
    if (status.ok()) {
      status = ValidateBundleFooter(
          fd, &validate_offset, file_size);
    }
  }
  if (!status.ok()) {
    ::close(fd);
    return status;
  }

  const fs::path destination_parent =
      fs::path(destination).parent_path();
  if (!destination_parent.empty()) {
    fs::create_directories(destination_parent, error);
    if (error) {
      ::close(fd);
      return Status::IOError(
          "create snapshot destination parent: " + error.message());
    }
  }
  std::string staging;
  status = CreateStagingDirectory(destination, &staging);
  if (!status.ok()) {
    ::close(fd);
    return status;
  }

  std::set<std::string> directories;
  directories.insert(staging);
  // v2 只单遍流式写入 staging，不再调用 Validate 做整文件预扫描。
  if (version == kBundleVersionV1) {
    status = UnpackV1Body(
        fd, &offset, file_size, file_count, staging, &directories);
  } else {
    status = UnpackV2Body(
        fd, &offset, file_size, file_count, staging, &directories);
  }
  if (status.ok()) {
    status = ValidateBundleFooter(fd, &offset, file_size);
  }
  const int close_result = ::close(fd);
  if (status.ok() && close_result < 0) {
    status = MakeIoError("close snapshot bundle");
  }
  if (status.ok()) {
    std::vector<std::string> sorted_directories(
        directories.begin(), directories.end());
    std::sort(
        sorted_directories.begin(), sorted_directories.end(),
        [](const std::string& lhs, const std::string& rhs) {
          return lhs.size() > rhs.size();
        });
    for (const std::string& directory : sorted_directories) {
      status = SyncDirectory(directory);
      if (!status.ok()) {
        break;
      }
    }
  }
  if (status.ok() &&
      ::rename(staging.c_str(), destination.c_str()) < 0) {
    status = MakeIoError("rename snapshot destination");
  }
  if (!status.ok()) {
    std::error_code ignored;
    fs::remove_all(staging, ignored);
    return status;
  }
  return SyncDirectory(ParentDirectory(destination));
}

}  // namespace raftkv
