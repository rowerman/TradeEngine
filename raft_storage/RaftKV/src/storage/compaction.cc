#include "compaction_internal.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "raftkv/storage/iterator.h"
#include "raftkv/storage/merging_iterator.h"
#include "raftkv/storage/sstable.h"

namespace raftkv {
namespace {

bool KeyInFile(const std::string& key,
               const FileMetaData& metadata) {
  return metadata.smallest_key <= key &&
         key <= metadata.largest_key;
}

bool CanDropDeletion(const Version& version,
                     const CompactionInput& input,
                     const std::string& key) {
  if (input.target_level + 1 != kNumLevels) {
    return false;
  }
  for (uint32_t level = 0; level < input.source_level; ++level) {
    for (const FileMetaData& metadata : version.levels[level]) {
      if (KeyInFile(key, metadata)) {
        return false;
      }
    }
  }
  return true;
}

void RemoveOutputFiles(
    const std::vector<std::string>& output_paths) {
  for (const std::string& path : output_paths) {
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
  }
}

bool IsFileExpiredByTtl(const FileMetaData& meta,
                        uint64_t ttl_watermark_ns,
                        uint64_t ttl_ns) {
  return ttl_ns > 0 &&
         meta.has_time_meta &&
         ttl_watermark_ns > meta.max_ts_ns &&
         (ttl_watermark_ns - meta.max_ts_ns) > ttl_ns;
}

bool KeyRangesOverlap(const FileMetaData& a,
                      const FileMetaData& b) {
  return a.smallest_key <= b.largest_key &&
         b.smallest_key <= a.largest_key;
}

bool IsOlderOrLower(uint32_t level_a,
                    const FileMetaData& a,
                    uint32_t level_b,
                    const FileMetaData& b) {
  if (level_b > level_a) {
    return true;
  }
  return level_a == 0 && level_b == 0 &&
         b.file_number < a.file_number;
}

SSTableBuilderOptions CompactionOutputOptions(
    const VersionSetOptions& options,
    uint32_t target_level) {
  SSTableBuilderOptions output = options.sstable_options;
  if (!options.enable_tiered_compaction) {
    return output;
  }
  if (target_level >= options.cold_tier_min_level) {
    output.format_version = 2;
    output.tier = 1;
    output.compression = options.cold_compression;
    output.enable_ts_columnar = options.cold_enable_ts_columnar;
  } else {
    output.tier = 0;
    output.compression = BlockCompressionType::kNone;
    output.enable_ts_columnar = false;
  }
  return output;
}

}  // namespace

std::vector<FileDeletion> CollectSafeTtlDeletions(
    const Version& version,
    uint64_t ttl_watermark_ns,
    uint64_t ttl_ns) {
  std::array<std::vector<bool>, kNumLevels> evict;
  bool any_expired = false;
  for (uint32_t level = 0; level < kNumLevels; ++level) {
    const std::vector<FileMetaData>& files =
        version.levels[level];
    evict[level].assign(files.size(), false);
    for (size_t index = 0; index < files.size(); ++index) {
      if (IsFileExpiredByTtl(
              files[index], ttl_watermark_ns, ttl_ns)) {
        evict[level][index] = true;
        any_expired = true;
      }
    }
  }
  if (!any_expired) {
    return {};
  }

  bool changed = true;
  while (changed) {
    changed = false;
    for (uint32_t la = 0; la < kNumLevels; ++la) {
      for (size_t ia = 0;
           ia < version.levels[la].size(); ++ia) {
        if (!evict[la][ia]) {
          continue;
        }
        const FileMetaData& a = version.levels[la][ia];
        bool blocked = false;
        for (uint32_t lb = la;
             lb < kNumLevels && !blocked; ++lb) {
          for (size_t ib = 0;
               ib < version.levels[lb].size(); ++ib) {
            const FileMetaData& b =
                version.levels[lb][ib];
            if (!IsOlderOrLower(la, a, lb, b) ||
                !KeyRangesOverlap(a, b)) {
              continue;
            }
            if (!evict[lb][ib]) {
              blocked = true;
              break;
            }
          }
        }
        if (blocked) {
          evict[la][ia] = false;
          changed = true;
        }
      }
    }
  }

  std::vector<FileDeletion> deletions;
  for (uint32_t level = 0; level < kNumLevels; ++level) {
    for (size_t index = 0;
         index < version.levels[level].size(); ++index) {
      if (evict[level][index]) {
        deletions.push_back(FileDeletion{
            level,
            version.levels[level][index].file_number});
      }
    }
  }
  return deletions;
}

Status RunCompaction(const std::string& directory,
                     const VersionPtr& input_version,
                     const CompactionInput& input,
                     VersionSet* version_set) {
  if (input_version == nullptr || version_set == nullptr ||
      directory.empty() ||
      input.source_level >= input.target_level ||
      input.target_level >= kNumLevels ||
      input.source_files.empty()) {
    return Status::InvalidArgument("invalid compaction input");
  }

  std::vector<std::unique_ptr<SSTableReader>> readers;
  std::vector<std::unique_ptr<StorageIterator>> children;
  std::vector<FileMetaData> all_inputs = input.source_files;
  all_inputs.insert(all_inputs.end(),
                    input.target_files.begin(),
                    input.target_files.end());
  readers.reserve(all_inputs.size());
  children.reserve(all_inputs.size());
  for (const FileMetaData& metadata : all_inputs) {
    std::unique_ptr<SSTableReader> reader;
    const Status status = SSTableReader::Open(
        version_set->TableFileName(metadata.file_number),
        nullptr, &reader);
    if (!status.ok()) {
      return status;
    }
    children.push_back(reader->NewIterator());
    readers.push_back(std::move(reader));
  }

  MergingIterator merger(
      std::move(children), DeletionOutputPolicy::kKeep);
  merger.SeekToFirst();
  if (!merger.status().ok()) {
    return merger.status();
  }

  VersionEdit edit;
  for (const FileMetaData& metadata : input.source_files) {
    edit.deleted_files.push_back(
        FileDeletion{input.source_level, metadata.file_number});
  }
  for (const FileMetaData& metadata : input.target_files) {
    edit.deleted_files.push_back(
        FileDeletion{input.target_level, metadata.file_number});
  }

  const SSTableBuilderOptions output_options =
      CompactionOutputOptions(version_set->options(),
                              input.target_level);

  std::vector<std::string> output_paths;
  std::unique_ptr<SSTableBuilder> builder;
  std::string current_path;
  std::string smallest_key;
  std::string largest_key;
  uint64_t current_file_number = 0;
  uint64_t estimated_size = 0;
  bool has_output_entry = false;

  auto finish_output = [&]() -> Status {
    if (builder == nullptr) {
      return Status::OK();
    }
    Status status = builder->Finish();
    builder.reset();
    if (!status.ok()) {
      return status;
    }

    std::error_code size_error;
    const uint64_t file_size =
        std::filesystem::file_size(current_path, size_error);
    if (size_error || file_size == 0) {
      return Status::IOError("read compacted sstable size");
    }

    FileMetaData metadata;
    metadata.file_number = current_file_number;
    metadata.file_size = file_size;
    metadata.smallest_key = smallest_key;
    metadata.largest_key = largest_key;
    const bool wrote_v2 =
        output_options.format_version == 2 ||
        output_options.compression != BlockCompressionType::kNone ||
        output_options.enable_ts_columnar;
    if (wrote_v2) {
      // 直接读取 v2 SSTable 扩展块，保持 MANIFEST 元数据一致。
      std::unique_ptr<SSTableReader> reader;
      const Status read_status =
          SSTableReader::Open(current_path, nullptr, &reader);
      if (!read_status.ok()) {
        return read_status;
      }
      const SSTableTimeMeta& time_meta = reader->time_meta();
      metadata.has_time_meta = time_meta.has_time_meta;
      metadata.min_ts_ns = time_meta.min_ts_ns;
      metadata.max_ts_ns = time_meta.max_ts_ns;
      metadata.min_symbol = time_meta.min_symbol;
      metadata.max_symbol = time_meta.max_symbol;
      metadata.tier = time_meta.tier;
    }
    status = ValidateFileMetaData(metadata);
    if (!status.ok()) {
      return status;
    }
    edit.added_files.push_back(
        FileAddition{input.target_level, std::move(metadata)});
    smallest_key.clear();
    largest_key.clear();
    current_file_number = 0;
    current_path.clear();
    estimated_size = 0;
    has_output_entry = false;
    return Status::OK();
  };

  Status status = Status::OK();
  while (merger.Valid()) {
    const InternalKey key = merger.key();
    std::string value = merger.value().ToString();
    const std::string user_key = key.user_key;
    const bool deletion = key.type == ValueType::kDeletion;
    const bool drop =
        deletion &&
        CanDropDeletion(*input_version, input, user_key);
    if (!drop) {
      if (builder != nullptr &&
          estimated_size >= kTargetSSTableFileSize) {
        status = finish_output();
        if (!status.ok()) {
          break;
        }
      }

      if (builder == nullptr) {
        status = version_set->NewFileNumber(&current_file_number);
        if (!status.ok()) {
          break;
        }
        current_path =
            version_set->TableFileName(current_file_number);
        builder = std::make_unique<SSTableBuilder>(
            current_path, output_options);
        output_paths.push_back(current_path);
      }

      status = builder->Add(key, Slice(value));
      if (!status.ok()) {
        break;
      }
      if (!has_output_entry) {
        smallest_key = user_key;
        has_output_entry = true;
      }
      largest_key = user_key;
      estimated_size += user_key.size() + value.size() + 32;
    }
    merger.Next();
  }

  if (status.ok() && !merger.status().ok()) {
    status = merger.status();
  }
  if (status.ok()) {
    status = finish_output();
  }
  if (!status.ok()) {
    builder.reset();
    RemoveOutputFiles(output_paths);
    return status;
  }

  status = version_set->LogAndApply(std::move(edit));
  if (!status.ok()) {
    RemoveOutputFiles(output_paths);
    return status;
  }
  return Status::OK();
}

}  // namespace raftkv
