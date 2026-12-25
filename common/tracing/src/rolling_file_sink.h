#ifndef TE_TRACING_INTERNAL_ROLLING_FILE_SINK_H
#define TE_TRACING_INTERNAL_ROLLING_FILE_SINK_H

#include "te/tracing/types.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace te::tracing::internal {

struct RollingFileConfig {
  std::string directory;
  std::string file_prefix = "trace_";
  std::string file_suffix = ".bin";
  // Rotates before a write that would make the active segment too large.
  std::size_t max_segment_bytes = 64 * 1024;
  // Zero disables time-based rotation.
  std::uint64_t max_segment_age_ns = 0;
  // Both quotas are hard limits; zero is invalid.
  std::size_t max_files = 4;
  std::size_t max_total_bytes = 256 * 1024;
  bool fsync_on_rotate = false;
};

// The sink has one writer contract: all mutating and diagnostic calls must be
// serialized by the caller. Writes store complete TraceRecord objects without
// a file header.
class RollingFileSink final {
 public:
  explicit RollingFileSink(RollingFileConfig config);
  ~RollingFileSink();

  RollingFileSink(const RollingFileSink&) = delete;
  RollingFileSink& operator=(const RollingFileSink&) = delete;
  RollingFileSink(RollingFileSink&&) = delete;
  RollingFileSink& operator=(RollingFileSink&&) = delete;

  // Validates the configuration and directory, scans existing canonical
  // segment files, enforces the quotas, and creates the next segment.
  [[nodiscard]] bool Open();

  // Rotates before writing when the size, time, or total-byte quota requires
  // it. The convenience overload uses record.timestamp_ns as now_ns.
  [[nodiscard]] bool Write(const TraceRecord& record,
                           std::uint64_t now_ns);
  [[nodiscard]] bool Write(const TraceRecord& record);

  // Unconditionally closes the active segment and opens the next one.
  [[nodiscard]] bool Rotate();

  // Writes reach the kernel on Write(); Flush() additionally calls fsync().
  [[nodiscard]] bool Flush() noexcept;

  // Close() fsyncs only when fsync_on_rotate is enabled. It is idempotent.
  [[nodiscard]] bool Close() noexcept;

  [[nodiscard]] std::string CurrentSegmentPath() const;
  [[nodiscard]] std::size_t SegmentCount() const noexcept;
  [[nodiscard]] std::size_t TotalBytes() const noexcept;
  [[nodiscard]] std::uint64_t WrittenRecords() const noexcept;
  [[nodiscard]] std::uint64_t DeletedSegments() const noexcept;
  [[nodiscard]] std::vector<std::string> ListSegmentFiles() const;

 private:
  struct SegmentFile {
    std::uint64_t index = 0;
    std::size_t bytes = 0;
    std::string path;
  };

  [[nodiscard]] bool ValidConfig() const noexcept;
  [[nodiscard]] bool ScanExistingSegments();
  [[nodiscard]] bool ParseSegmentIndex(const char* name,
                                       std::uint64_t& index) const;
  [[nodiscard]] std::string SegmentPath(std::uint64_t index) const;
  [[nodiscard]] bool CreateNextSegment();
  [[nodiscard]] bool NeedsRotation(std::uint64_t now_ns) const noexcept;
  [[nodiscard]] bool RollSegment(std::size_t bytes_to_reserve);
  [[nodiscard]] bool EnforceQuota(
      std::size_t bytes_to_reserve) noexcept;
  [[nodiscard]] bool CloseCurrent(bool sync_if_configured) noexcept;
  [[nodiscard]] bool FlushDescriptor() noexcept;
  [[nodiscard]] bool WriteRecord(const TraceRecord& record) noexcept;

  RollingFileConfig config_;
  std::vector<SegmentFile> segments_;
  std::size_t total_bytes_ = 0;
  std::uint64_t next_segment_index_ = 1;
  std::uint64_t current_segment_index_ = 0;
  std::uint64_t segment_start_ns_ = 0;
  std::uint64_t written_records_ = 0;
  std::uint64_t deleted_segments_ = 0;
  int fd_ = -1;
  bool current_has_records_ = false;
};

}  // namespace te::tracing::internal

#endif  // TE_TRACING_INTERNAL_ROLLING_FILE_SINK_H
