#ifndef TE_TRACING_INTERNAL_MMAP_RING_FILE_H
#define TE_TRACING_INTERNAL_MMAP_RING_FILE_H

#include "te/tracing/types.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace te::tracing::internal {

inline constexpr std::array<std::uint8_t, 8> kMmapFileMagic = {
    'T', 'E', 'T', 'R', 'C', 'F', 'L', '1'};
inline constexpr std::uint32_t kMmapFileVersion = 1;

struct alignas(4096) FileHeader {
  std::array<std::uint8_t, 8> magic;
  std::uint32_t version;
  std::uint32_t slot_size;
  std::uint64_t capacity;
  std::uint64_t write_index;
  std::array<std::uint8_t, 4096 - 32> reserved;
};

static_assert(sizeof(FileHeader) == 4096,
              "FileHeader must occupy one 4 KiB page");
static_assert(alignof(FileHeader) == 4096,
              "FileHeader must be 4 KiB aligned");
static_assert(offsetof(FileHeader, magic) == 0,
              "FileHeader::magic offset changed");
static_assert(offsetof(FileHeader, version) == 8,
              "FileHeader::version offset changed");
static_assert(offsetof(FileHeader, slot_size) == 12,
              "FileHeader::slot_size offset changed");
static_assert(offsetof(FileHeader, capacity) == 16,
              "FileHeader::capacity offset changed");
static_assert(offsetof(FileHeader, write_index) == 24,
              "FileHeader::write_index offset changed");

inline constexpr std::size_t kRingSlotPayloadOffset =
    offsetof(RingSlot, checksum);
inline constexpr std::size_t kRingSlotPayloadBytes =
    sizeof(RingSlot) - kRingSlotPayloadOffset;
inline constexpr std::size_t kRingSlotPayloadWords =
    kRingSlotPayloadBytes / sizeof(std::uint64_t);

static_assert(kRingSlotPayloadOffset == 8,
              "RingSlot payload must start after slot_gen");
static_assert(kRingSlotPayloadBytes == 120,
              "RingSlot payload must occupy 120 bytes");
static_assert(kRingSlotPayloadBytes % sizeof(std::uint64_t) == 0,
              "RingSlot payload must be uint64_t aligned");
static_assert(kRingSlotPayloadWords == 15,
              "RingSlot payload must contain 15 uint64_t words");
static_assert(kRingSlotPayloadOffset % alignof(std::uint64_t) == 0,
              "RingSlot payload must have uint64_t alignment");

std::uint32_t Crc32c(const std::uint8_t* data,
                     std::size_t size) noexcept;
std::uint32_t Crc32c(const TraceRecord& record) noexcept;

// The file supports one writer at a time. Concurrent reads are safe.
//
// Crash durability boundary:
// - Process crash / SIGKILL: Linux page cache retains pages written through
//   the shared mapping. Reopening decodes every committed complete slot and
//   skips half-written or corrupt slots without crashing.
// - Power loss / kernel panic: MS_ASYNC is advisory on Linux 2.6.19+ and does
//   not bound the power-loss window. For strong durability without writer
//   stalls, call Sync(false) periodically from a background thread. Setting
//   every_n_writes to 0 disables periodic msync.
class MmapRingFile final {
 public:
  struct ReadStats {
    std::size_t valid_count = 0;
    std::size_t skipped_empty = 0;
    std::size_t skipped_torn = 0;
    std::size_t skipped_corrupt = 0;

    [[nodiscard]] std::size_t total_skipped() const noexcept {
      return skipped_empty + skipped_torn + skipped_corrupt;
    }
  };

  enum class MsyncMode : std::uint8_t {
    kNone = 0,
    kAsync = 1,
    kSync = 2,
  };

  struct MsyncOptions {
    MsyncMode mode = MsyncMode::kNone;
    std::uint64_t every_n_writes = 0;
  };

  static std::unique_ptr<MmapRingFile> CreateOrOpen(
      const std::string& path, std::uint64_t capacity) noexcept;
  static std::unique_ptr<MmapRingFile> CreateOrOpen(
      const std::string& path,
      std::uint64_t capacity,
      MsyncOptions options) noexcept;
  static std::unique_ptr<MmapRingFile> OpenReadOnly(
      const std::string& path) noexcept;

  ~MmapRingFile();

  MmapRingFile(const MmapRingFile&) = delete;
  MmapRingFile& operator=(const MmapRingFile&) = delete;
  MmapRingFile(MmapRingFile&&) = delete;
  MmapRingFile& operator=(MmapRingFile&&) = delete;

  // Returns false for read-only mappings or an exhausted generation space.
  // Periodic msync is best effort and never changes the success of a write.
  bool Write(const TraceRecord& record) noexcept;

  // Returns the number of complete, checksum-valid records copied to out.
  // Torn and corrupt slots are skipped.
  std::size_t ReadLatest(std::vector<TraceRecord>& out) const;
  std::size_t ReadLatest(std::vector<TraceRecord>& out,
                         ReadStats* stats) const;

  // slot_idx is a physical ring position in [0, capacity).
  bool ReadSlot(std::uint64_t slot_idx,
                TraceRecord& out) const noexcept;

  // Explicitly flushes the mapping. Returns false for a read-only mapping or
  // when msync fails.
  bool Sync(bool async = true) noexcept;

  [[nodiscard]] std::uint64_t WriteIndex() const noexcept;
  [[nodiscard]] std::uint64_t Capacity() const noexcept;
  [[nodiscard]] const std::string& Path() const noexcept;

 private:
  enum class SlotReadResult : std::uint8_t {
    kValid,
    kEmpty,
    kTorn,
    kCorrupt,
  };

  MmapRingFile() = default;

  bool OpenWritable(const std::string& path, std::uint64_t capacity);
  bool OpenRead(const std::string& path);
  bool MapFile(int prot, std::uint64_t file_size) noexcept;
  SlotReadResult TryReadLinear(std::uint64_t linear_idx,
                               TraceRecord& out) const noexcept;
  SlotReadResult TryReadSlot(const RingSlot* slot,
                             std::uint64_t expected_generation,
                             TraceRecord& out) const noexcept;

  int fd_ = -1;
  void* mapping_ = nullptr;
  std::size_t mapping_size_ = 0;
  FileHeader* header_ = nullptr;
  RingSlot* slots_ = nullptr;
  bool writable_ = false;
  std::string path_;
  MsyncOptions msync_options_;
};

}  // namespace te::tracing::internal

#endif  // TE_TRACING_INTERNAL_MMAP_RING_FILE_H
