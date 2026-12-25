#include "mmap_ring_file.h"

#include <array>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace te::tracing::internal {
namespace {

constexpr std::uint32_t kCrc32cPolynomial = 0x82F63B78u;
constexpr std::uint64_t kMaxGenerationIndex =
    (std::numeric_limits<std::uint64_t>::max() - 2u) / 2u;

bool ComputeFileSize(std::uint64_t capacity,
                     std::uint64_t* file_size) noexcept {
  if (capacity == 0 ||
      capacity >
          (std::numeric_limits<std::uint64_t>::max() -
           sizeof(FileHeader)) /
              sizeof(RingSlot)) {
    return false;
  }
  const std::uint64_t size =
      sizeof(FileHeader) + capacity * sizeof(RingSlot);
  const auto max_off = static_cast<std::uint64_t>(
      std::numeric_limits<off_t>::max());
  if (size > max_off ||
      size > static_cast<std::uint64_t>(
                 std::numeric_limits<std::size_t>::max())) {
    return false;
  }
  *file_size = size;
  return true;
}

bool ReadExact(int fd,
               void* destination,
               std::size_t size,
               off_t offset) noexcept {
  auto* bytes = static_cast<std::uint8_t*>(destination);
  std::size_t completed = 0;
  while (completed < size) {
    const ssize_t result =
        ::pread(fd, bytes + completed, size - completed,
                offset + static_cast<off_t>(completed));
    if (result > 0) {
      completed += static_cast<std::size_t>(result);
      continue;
    }
    if (result < 0 && errno == EINTR) {
      continue;
    }
    return false;
  }
  return true;
}

bool SizeNewFile(int fd, std::uint64_t size) noexcept {
  int allocation_result = 0;
  do {
    allocation_result =
        ::posix_fallocate(fd, 0, static_cast<off_t>(size));
  } while (allocation_result == EINTR);
  if (allocation_result == 0) {
    return true;
  }
  if (allocation_result != EOPNOTSUPP &&
      allocation_result != ENOSYS) {
    return false;
  }

  int truncate_result = 0;
  do {
    truncate_result =
        ::ftruncate(fd, static_cast<off_t>(size));
  } while (truncate_result != 0 && errno == EINTR);
  return truncate_result == 0;
}

bool ValidateHeader(const FileHeader& header,
                    std::uint64_t expected_capacity,
                    std::uint64_t file_size) noexcept {
  std::uint64_t expected_size = 0;
  return header.magic == kMmapFileMagic &&
         header.version == kMmapFileVersion &&
         header.slot_size == sizeof(RingSlot) &&
         header.capacity == expected_capacity &&
         ComputeFileSize(header.capacity, &expected_size) &&
         expected_size == file_size;
}

std::uint64_t ExpectedGeneration(std::uint64_t linear_idx) noexcept {
  return 2u * linear_idx + 2u;
}

}  // namespace

std::uint32_t Crc32c(const std::uint8_t* data,
                     std::size_t size) noexcept {
  std::uint32_t crc = 0xFFFFFFFFu;
  for (std::size_t byte_idx = 0; byte_idx < size; ++byte_idx) {
    crc ^= data[byte_idx];
    for (unsigned bit = 0; bit < 8; ++bit) {
      crc = (crc >> 1u) ^
            ((crc & 1u) != 0 ? kCrc32cPolynomial : 0u);
    }
  }
  return ~crc;
}

std::uint32_t Crc32c(const TraceRecord& record) noexcept {
  return Crc32c(reinterpret_cast<const std::uint8_t*>(&record),
                sizeof(record));
}

MmapRingFile::~MmapRingFile() {
  if (mapping_ != nullptr) {
    ::munmap(mapping_, mapping_size_);
  }
  if (fd_ >= 0) {
    ::close(fd_);
  }
}

std::unique_ptr<MmapRingFile> MmapRingFile::CreateOrOpen(
    const std::string& path, std::uint64_t capacity) noexcept {
  return CreateOrOpen(path, capacity, MsyncOptions{});
}

std::unique_ptr<MmapRingFile> MmapRingFile::CreateOrOpen(
    const std::string& path,
    std::uint64_t capacity,
    MsyncOptions options) noexcept {
  if (path.empty() ||
      capacity == 0 ||
      (options.mode != MsyncMode::kNone &&
       options.mode != MsyncMode::kAsync &&
       options.mode != MsyncMode::kSync)) {
    return nullptr;
  }
  try {
    std::unique_ptr<MmapRingFile> file(new MmapRingFile());
    file->msync_options_ = options;
    if (!file->OpenWritable(path, capacity)) {
      return nullptr;
    }
    return file;
  } catch (...) {
    return nullptr;
  }
}

std::unique_ptr<MmapRingFile> MmapRingFile::OpenReadOnly(
    const std::string& path) noexcept {
  if (path.empty()) {
    return nullptr;
  }
  try {
    std::unique_ptr<MmapRingFile> file(new MmapRingFile());
    if (!file->OpenRead(path)) {
      return nullptr;
    }
    return file;
  } catch (...) {
    return nullptr;
  }
}

bool MmapRingFile::OpenWritable(const std::string& path,
                                std::uint64_t capacity) {
  path_ = path;
  std::uint64_t expected_size = 0;
  if (!ComputeFileSize(capacity, &expected_size)) {
    return false;
  }

  fd_ = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
  if (fd_ < 0) {
    return false;
  }

  struct stat file_stat {};
  if (::fstat(fd_, &file_stat) != 0) {
    return false;
  }
  if (!S_ISREG(file_stat.st_mode) || file_stat.st_size < 0) {
    return false;
  }

  if (file_stat.st_size == 0) {
    if (!SizeNewFile(fd_, expected_size) ||
        !MapFile(PROT_READ | PROT_WRITE, expected_size)) {
      return false;
    }

    std::memset(mapping_, 0, sizeof(FileHeader));
    header_->magic = kMmapFileMagic;
    header_->version = kMmapFileVersion;
    header_->slot_size = sizeof(RingSlot);
    header_->capacity = capacity;
    __atomic_store_n(&header_->write_index, 0u, __ATOMIC_RELEASE);
    writable_ = true;
    return true;
  }

  FileHeader persisted_header {};
  const auto actual_size =
      static_cast<std::uint64_t>(file_stat.st_size);
  if (actual_size != expected_size ||
      !ReadExact(fd_, &persisted_header, sizeof(persisted_header), 0) ||
      !ValidateHeader(persisted_header, capacity, actual_size) ||
      !MapFile(PROT_READ | PROT_WRITE, expected_size)) {
    return false;
  }
  writable_ = true;
  return true;
}

bool MmapRingFile::OpenRead(const std::string& path) {
  path_ = path;
  fd_ = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd_ < 0) {
    return false;
  }

  struct stat file_stat {};
  if (::fstat(fd_, &file_stat) != 0) {
    return false;
  }
  if (!S_ISREG(file_stat.st_mode) || file_stat.st_size < 0 ||
      file_stat.st_size < static_cast<off_t>(sizeof(FileHeader))) {
    return false;
  }

  FileHeader persisted_header {};
  if (!ReadExact(fd_, &persisted_header, sizeof(persisted_header), 0)) {
    return false;
  }
  const auto actual_size =
      static_cast<std::uint64_t>(file_stat.st_size);
  if (!ValidateHeader(persisted_header,
                      persisted_header.capacity,
                      actual_size) ||
      !MapFile(PROT_READ, actual_size)) {
    return false;
  }
  return true;
}

bool MmapRingFile::MapFile(int prot,
                           std::uint64_t file_size) noexcept {
  const std::size_t size = static_cast<std::size_t>(file_size);
  void* const mapping =
      ::mmap(nullptr, size, prot, MAP_SHARED, fd_, 0);
  if (mapping == MAP_FAILED) {
    return false;
  }
  mapping_ = mapping;
  mapping_size_ = size;
  header_ = static_cast<FileHeader*>(mapping_);
  slots_ = reinterpret_cast<RingSlot*>(
      static_cast<std::uint8_t*>(mapping_) + sizeof(FileHeader));
  return true;
}

bool MmapRingFile::Write(const TraceRecord& record) noexcept {
  if (!writable_ || header_ == nullptr || slots_ == nullptr) {
    return false;
  }

  const std::uint64_t write_index =
      __atomic_load_n(&header_->write_index, __ATOMIC_RELAXED);
  if (write_index > kMaxGenerationIndex) {
    return false;
  }

  const std::uint32_t checksum = Crc32c(record);
  std::array<std::uint64_t, kRingSlotPayloadWords> payload_words{};
  std::memcpy(&payload_words[0], &checksum, sizeof(checksum));
  std::memcpy(reinterpret_cast<std::uint8_t*>(payload_words.data()) +
                  (offsetof(RingSlot, record) - kRingSlotPayloadOffset),
              &record, sizeof(record));

  RingSlot* const slot = &slots_[write_index % header_->capacity];
  const std::uint64_t odd_generation = 2u * write_index + 1u;
  __atomic_store_n(&slot->slot_gen, odd_generation, __ATOMIC_RELAXED);
  std::atomic_thread_fence(std::memory_order_release);

  // Payload words require 8-byte alignment; fields are copied through the
  // local buffer, never accessed directly in live mmap memory.
  auto* const slot_words =
      reinterpret_cast<std::uint64_t*>(
          reinterpret_cast<std::uint8_t*>(slot) +
          kRingSlotPayloadOffset);
  for (std::size_t word_idx = 0;
       word_idx < kRingSlotPayloadWords;
       ++word_idx) {
    __atomic_store_n(&slot_words[word_idx],
                     payload_words[word_idx],
                     __ATOMIC_RELAXED);
  }

  __atomic_store_n(&slot->slot_gen,
                   odd_generation + 1u,
                   __ATOMIC_RELEASE);
  __atomic_store_n(&header_->write_index,
                   write_index + 1u,
                   __ATOMIC_RELEASE);
  if (msync_options_.mode != MsyncMode::kNone &&
      msync_options_.every_n_writes > 0 &&
      (write_index + 1u) % msync_options_.every_n_writes == 0) {
    (void)Sync(msync_options_.mode == MsyncMode::kAsync);
  }
  return true;
}

std::size_t MmapRingFile::ReadLatest(
    std::vector<TraceRecord>& out) const {
  return ReadLatest(out, nullptr);
}

std::size_t MmapRingFile::ReadLatest(
    std::vector<TraceRecord>& out,
    ReadStats* stats) const {
  out.clear();
  if (stats != nullptr) {
    *stats = {};
  }
  if (header_ == nullptr || slots_ == nullptr) {
    return 0;
  }

  const std::uint64_t write_index =
      __atomic_load_n(&header_->write_index, __ATOMIC_ACQUIRE);
  const std::uint64_t capacity =
      __atomic_load_n(&header_->capacity, __ATOMIC_RELAXED);
  const std::uint64_t count =
      write_index < capacity ? write_index : capacity;
  const std::uint64_t first = write_index - count;
  out.reserve(static_cast<std::size_t>(count));

  for (std::uint64_t offset = 0; offset < count; ++offset) {
    TraceRecord record{};
    switch (TryReadLinear(first + offset, record)) {
      case SlotReadResult::kValid:
        out.push_back(record);
        if (stats != nullptr) {
          ++stats->valid_count;
        }
        break;
      case SlotReadResult::kEmpty:
        if (stats != nullptr) {
          ++stats->skipped_empty;
        }
        break;
      case SlotReadResult::kTorn:
        if (stats != nullptr) {
          ++stats->skipped_torn;
        }
        break;
      case SlotReadResult::kCorrupt:
        if (stats != nullptr) {
          ++stats->skipped_corrupt;
        }
        break;
    }
  }
  return out.size();
}

bool MmapRingFile::ReadSlot(std::uint64_t slot_idx,
                            TraceRecord& out) const noexcept {
  if (header_ == nullptr || slots_ == nullptr ||
      slot_idx >=
          __atomic_load_n(&header_->capacity, __ATOMIC_RELAXED)) {
    return false;
  }
  return TryReadSlot(&slots_[slot_idx], 0, out) ==
         SlotReadResult::kValid;
}

bool MmapRingFile::Sync(bool async) noexcept {
  if (!writable_ || mapping_ == nullptr || mapping_size_ == 0) {
    return false;
  }
  int result = 0;
  do {
    result = ::msync(mapping_,
                     mapping_size_,
                     async ? MS_ASYNC : MS_SYNC);
  } while (result != 0 && errno == EINTR);
  return result == 0;
}

MmapRingFile::SlotReadResult
MmapRingFile::TryReadLinear(std::uint64_t linear_idx,
                            TraceRecord& out) const noexcept {
  if (linear_idx > kMaxGenerationIndex) {
    return SlotReadResult::kTorn;
  }
  const std::uint64_t capacity =
      __atomic_load_n(&header_->capacity, __ATOMIC_RELAXED);
  return TryReadSlot(&slots_[linear_idx % capacity],
                     ExpectedGeneration(linear_idx),
                     out);
}

MmapRingFile::SlotReadResult
MmapRingFile::TryReadSlot(const RingSlot* slot,
                          std::uint64_t expected_generation,
                          TraceRecord& out) const noexcept {
  const std::uint64_t first_generation =
      __atomic_load_n(&slot->slot_gen, __ATOMIC_ACQUIRE);
  if (first_generation == 0) {
    return SlotReadResult::kEmpty;
  }
  if ((first_generation & 1u) != 0 ||
      (expected_generation != 0 &&
       first_generation != expected_generation)) {
    return SlotReadResult::kTorn;
  }

  // Payload words require 8-byte alignment; fields are copied through the
  // local buffer, never accessed directly in live mmap memory.
  const auto* const slot_words =
      reinterpret_cast<const std::uint64_t*>(
          reinterpret_cast<const std::uint8_t*>(slot) +
          kRingSlotPayloadOffset);
  std::array<std::uint64_t, kRingSlotPayloadWords> payload_words{};
  for (std::size_t word_idx = 0;
       word_idx < kRingSlotPayloadWords;
       ++word_idx) {
    payload_words[word_idx] =
        __atomic_load_n(&slot_words[word_idx], __ATOMIC_RELAXED);
  }
  std::atomic_thread_fence(std::memory_order_acquire);

  const std::uint64_t second_generation =
      __atomic_load_n(&slot->slot_gen, __ATOMIC_RELAXED);
  if (first_generation != second_generation) {
    return SlotReadResult::kTorn;
  }

  const auto* const payload_bytes =
      reinterpret_cast<const std::uint8_t*>(payload_words.data());
  std::uint32_t checksum = 0;
  TraceRecord record{};
  std::memcpy(&checksum, payload_bytes, sizeof(checksum));
  std::memcpy(&record,
              payload_bytes +
                  (offsetof(RingSlot, record) -
                   kRingSlotPayloadOffset),
              sizeof(record));
  if (Crc32c(record) != checksum) {
    return SlotReadResult::kCorrupt;
  }

  out = record;
  return SlotReadResult::kValid;
}

std::uint64_t MmapRingFile::WriteIndex() const noexcept {
  return header_ == nullptr
             ? 0
             : __atomic_load_n(&header_->write_index,
                               __ATOMIC_ACQUIRE);
}

std::uint64_t MmapRingFile::Capacity() const noexcept {
  return header_ == nullptr
             ? 0
             : __atomic_load_n(&header_->capacity,
                               __ATOMIC_RELAXED);
}

const std::string& MmapRingFile::Path() const noexcept {
  return path_;
}

}  // namespace te::tracing::internal
