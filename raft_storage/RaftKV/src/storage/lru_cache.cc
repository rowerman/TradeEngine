#include "raftkv/storage/lru_cache.h"

#include <cstddef>
#include <string>
#include <utility>

namespace raftkv {

LRUCache::LRUCache(size_t capacity_bytes) : impl_(capacity_bytes) {}

LRUCache::~LRUCache() = default;

Status LRUCache::Insert(Key key, Value value) {
  if (value == nullptr) {
    return Status::InvalidArgument("lru value is null");
  }
  if (!impl_.Insert(std::move(key), std::move(value))) {
    return Status::InvalidArgument("lru entry exceeds capacity");
  }
  return Status::OK();
}

LRUCache::Value LRUCache::Lookup(const Key& key) {
  return impl_.Lookup(key);
}

bool LRUCache::Erase(const Key& key) {
  return impl_.Erase(key);
}

void LRUCache::Clear() {
  impl_.Clear();
}

size_t LRUCache::Capacity() const {
  return impl_.Capacity();
}

size_t LRUCache::Usage() const {
  return impl_.Usage();
}

size_t LRUCache::Size() const {
  return impl_.Size();
}

}  // namespace raftkv
