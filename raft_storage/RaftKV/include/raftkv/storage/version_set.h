#ifndef RAFTKV_STORAGE_VERSION_SET_H_
#define RAFTKV_STORAGE_VERSION_SET_H_

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "raftkv/common/status.h"
#include "raftkv/storage/sstable.h"

namespace raftkv {

class MemTable;

inline constexpr uint32_t kNumLevels = 4;
inline constexpr size_t kL0CompactionTrigger = 4;
inline constexpr uint64_t kL1MaxBytes = 10ULL * 1024ULL * 1024ULL;
inline constexpr uint64_t kL2MaxBytes = 100ULL * 1024ULL * 1024ULL;
inline constexpr uint64_t kL3MaxBytes = 1024ULL * 1024ULL * 1024ULL;
inline constexpr uint64_t kTargetSSTableFileSize =
    2ULL * 1024ULL * 1024ULL;

// 单个不可变 SSTable 的用户键范围、磁盘占用与时间/标的元数据。
struct FileMetaData {
  uint64_t file_number = 0;
  uint64_t file_size = 0;
  std::string smallest_key;
  std::string largest_key;
  bool has_time_meta = false;
  uint64_t min_ts_ns = 0;
  uint64_t max_ts_ns = 0;
  uint32_t min_symbol = 0;
  uint32_t max_symbol = 0;
  uint32_t tier = 0;
};

// 发布后不可再修改；读取方通过 shared_ptr<const Version> 延长生命周期。
struct Version {
  std::array<std::vector<FileMetaData>, kNumLevels> levels;

  uint64_t TotalBytes(uint32_t level) const;
};

using VersionPtr = std::shared_ptr<const Version>;

struct FileAddition {
  uint32_t level = 0;
  FileMetaData metadata;
};

struct FileDeletion {
  uint32_t level = 0;
  uint64_t file_number = 0;
};

// 一次 Flush 或 Compaction 对 Version 的原子修改。
struct VersionEdit {
  std::vector<FileAddition> added_files;
  std::vector<FileDeletion> deleted_files;
  uint64_t last_sequence = 0;
  bool has_last_sequence = false;
  bool has_ttl_watermark_ns = false;
  uint64_t ttl_watermark_ns = 0;
};

// 校验单个文件的编号、大小、层范围和用户键范围。
Status ValidateFileMetaData(const FileMetaData& metadata);

// 校验 L0 新到旧、L1-L3 有序不重叠、文件编号全局唯一。
Status ValidateVersion(const Version& version);

// 在 base 上应用 edit；失败时不修改 output。
Status ApplyVersionEdit(const Version& base,
                        const VersionEdit& edit,
                        Version* output);

// Immutable MemTable 的后台 Flush 请求。
struct FlushRequest {
  std::shared_ptr<const MemTable> memtable;
  std::string wal_path;
};

struct VersionSetOptions {
  SSTableBuilderOptions sstable_options;
  uint64_t ttl_ns = 0;
  bool enable_tiered_compaction = false;
  uint32_t cold_tier_min_level = 2;
  BlockCompressionType cold_compression = BlockCompressionType::kMiniLz4;
  bool cold_enable_ts_columnar = true;
};

// 管理不可变 Version、MANIFEST、CURRENT 和文件编号。
class VersionSet {
 public:
  // 目录为空时创建，已有 CURRENT 时恢复。
  static Status Open(std::string directory,
                     std::unique_ptr<VersionSet>* version_set);
  static Status Open(std::string directory,
                     VersionSetOptions options,
                     std::unique_ptr<VersionSet>* version_set);
  // 只读校验目录可恢复性，不创建/改写任何文件。
  static Status ValidateDirectory(const std::string& directory);
  ~VersionSet();

  VersionSet(const VersionSet&) = delete;
  VersionSet& operator=(const VersionSet&) = delete;

  VersionPtr CurrentVersion() const;
  uint64_t LastSequence() const;
  uint64_t TtlWatermarkNs() const;
  Status AdvanceTtlWatermark(uint64_t watermark_ns);
  uint64_t NextFileNumber() const;

  Status NewFileNumber(uint64_t* file_number);
  Status LogAndApply(VersionEdit edit);

  Status MaybeScheduleFlush(FlushRequest request);
  Status MaybeScheduleCompaction();
  Status WaitForBackgroundWork();
  Status BackgroundStatus() const;


  std::string TableFileName(uint64_t file_number) const;
  std::string ManifestFileName(uint64_t file_number) const;
  Status GetLiveFiles(std::vector<std::string>* file_names) const;

  const std::string& directory() const;
  const VersionSetOptions& options() const;

 private:
  struct Impl;
  explicit VersionSet(std::unique_ptr<Impl> impl);

  std::unique_ptr<Impl> impl_;
};

}  // namespace raftkv

#endif  // RAFTKV_STORAGE_VERSION_SET_H_
