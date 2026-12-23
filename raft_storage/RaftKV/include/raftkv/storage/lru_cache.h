#ifndef RAFTKV_STORAGE_LRU_CACHE_H_
#define RAFTKV_STORAGE_LRU_CACHE_H_

#include <cstddef>
#include <memory>
#include <string>

#include "common_ds/lru_cache.h"
#include "raftkv/common/status.h"

namespace raftkv {

using common_ds::kLruEntryOverhead;

// 按近似字节容量淘汰最久未访问项的线程安全缓存（委托 common_ds 实现并适配 Status）。
class LRUCache {
 public:
  using Key = common_ds::ByteWeightedLRUCache::Key;
  using Value = common_ds::ByteWeightedLRUCache::Value;

  explicit LRUCache(size_t capacity_bytes);
  ~LRUCache();

  LRUCache(const LRUCache&) = delete;
  LRUCache& operator=(const LRUCache&) = delete;

  // 插入或更新；失败时保留原缓存状态。
  Status Insert(Key key, Value value);

  // 命中时刷新为最近使用；未命中返回空指针。
  Value Lookup(const Key& key);

  bool Erase(const Key& key);
  void Clear();

  size_t Capacity() const;
  size_t Usage() const;
  size_t Size() const;

 private:
  common_ds::ByteWeightedLRUCache impl_;
};

}  // namespace raftkv

#endif  // RAFTKV_STORAGE_LRU_CACHE_H_
