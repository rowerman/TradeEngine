#ifndef RAFTKV_STORAGE_LSM_TREE_H_
#define RAFTKV_STORAGE_LSM_TREE_H_

#include <cstddef>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "raftkv/common/status.h"
#include "raftkv/storage/sstable.h"
#include "raftkv/storage/ts_key_codec.h"

namespace raftkv {

// Raft 状态机使用的最小存储接口。
class StorageEngine {
 public:
  virtual ~StorageEngine() = default;

  virtual Status Put(const std::string& key,
                     const std::string& value) = 0;
  virtual Status Delete(const std::string& key) = 0;
  virtual Status Get(const std::string& key,
                     std::string* value) = 0;
  virtual Status Scan(
      const std::string& start_key,
      const std::string& end_key,
      size_t limit,
      std::vector<std::pair<std::string, std::string>>* out) = 0;
  virtual Status CreateCheckpoint(
      const std::string& checkpoint_dir) = 0;
  virtual Status RestoreFromCheckpoint(
      const std::string& checkpoint_dir) = 0;
};

struct LSMTOptions {
  size_t memtable_size_limit = 64U * 1024U;
  size_t block_cache_capacity = 8U * 1024U * 1024U;
  size_t max_immutable_memtables = 2;
  bool enable_bloom_filter = true;
  size_t sstable_block_size = kSSTableBlockSize;
  uint32_t sstable_format_version = 1;
  std::string ts_key_prefix = std::string(kDefaultTsKeyPrefix);
  uint64_t ttl_ns = 0;
  bool enable_tiered_compaction = false;
  uint32_t cold_tier_min_level = 2;
  BlockCompressionType cold_compression = BlockCompressionType::kMiniLz4;
  bool cold_enable_ts_columnar = true;
};

// 读取侧文件剪枝观测计数；用于测试与基准验证。
struct LSMTreeReadStats {
  uint64_t files_scanned = 0;
  uint64_t files_pruned_by_key = 0;
  uint64_t files_pruned_by_time = 0;
};

class LSMTree final : public StorageEngine {
 public:
  static Status Open(
      std::string directory,
      std::unique_ptr<LSMTree>* tree);
  static Status Open(
      std::string directory,
      LSMTOptions options,
      std::unique_ptr<LSMTree>* tree);

  ~LSMTree() override;

  LSMTree(const LSMTree&) = delete;
  LSMTree& operator=(const LSMTree&) = delete;

  Status Put(const std::string& key,
             const std::string& value) override;
  Status Delete(const std::string& key) override;
  Status Get(const std::string& key,
             std::string* value) override;
  Status Scan(
      const std::string& start_key,
      const std::string& end_key,
      size_t limit,
      std::vector<std::pair<std::string, std::string>>* out)
      override;
  Status CreateCheckpoint(
      const std::string& checkpoint_dir) override;
  Status RestoreFromCheckpoint(
      const std::string& checkpoint_dir) override;

  Status AdvanceTtlWatermark(uint64_t watermark_ns);

  const std::string& directory() const;
  LSMTreeReadStats ReadStats() const;

 private:
  struct Impl;
  explicit LSMTree(std::unique_ptr<Impl> impl);

  std::unique_ptr<Impl> impl_;
};

}  // namespace raftkv

#endif  // RAFTKV_STORAGE_LSM_TREE_H_
