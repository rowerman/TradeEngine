#ifndef RAFTKV_RAFT_SNAPSHOT_BUNDLE_H_
#define RAFTKV_RAFT_SNAPSHOT_BUNDLE_H_

#include <cstdint>
#include <string>

#include "raftkv/common/status.h"

namespace raftkv {

inline constexpr uint64_t kMaxSnapshotChunkSize =
    16ULL * 1024ULL * 1024ULL;

// 快照打包选项：默认生成 v2 流式格式并启用分块压缩。
struct SnapshotBundleOptions {
  bool enable_compression = true;
};

// 把目录中的普通文件按稳定顺序打包为单个 v2 bundle。
Status PackSnapshotDirectory(
    const std::string& source_directory,
    const std::string& bundle_path);

// 按指定选项打包目录；enable_compression 控制分块是否尝试 MiniLz4。
Status PackSnapshotDirectory(
    const std::string& source_directory,
    const std::string& bundle_path,
    const SnapshotBundleOptions& options);

// 把 bundle 流式解包到空目录；先写临时目录，全部校验通过后原子替换目标。
Status UnpackSnapshotDirectory(
    const std::string& bundle_path,
    const std::string& destination_directory);

// 流式校验完整 bundle（兼容 v1/v2），并返回文件大小供分块发送。
Status ValidateSnapshotBundle(
    const std::string& bundle_path,
    uint64_t* serialized_size);

}  // namespace raftkv

#endif  // RAFTKV_RAFT_SNAPSHOT_BUNDLE_H_
