#pragma once

#include <cstddef>
#include <limits>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>

namespace common_ds {

// 每个缓存项的固定近似开销。
inline constexpr std::size_t kLruEntryOverhead = 64;

// 按近似字节容量淘汰最久未访问项的线程安全 LRU 缓存。
class ByteWeightedLRUCache {
 public:
  using Key = std::string;
  using Value = std::shared_ptr<const std::string>;

  explicit ByteWeightedLRUCache(std::size_t capacity_bytes)
      : capacity_(capacity_bytes) {}

  ~ByteWeightedLRUCache() = default;

  ByteWeightedLRUCache(const ByteWeightedLRUCache&) = delete;
  ByteWeightedLRUCache& operator=(const ByteWeightedLRUCache&) = delete;

  // 插入或更新；value 为空或单条占用超过容量时返回 false 且保留原缓存状态。
  bool Insert(Key key, Value value) {
    if (value == nullptr) {
      return false;
    }
    const std::size_t charge = EntryCharge(key, value);
    if (charge > capacity_) {
      return false;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    const auto found = index_.find(key);
    if (found != index_.end()) {
      Entry& entry = *found->second;
      usage_bytes_ -= entry.charge;

      // 更新可能增大占用；只驱逐目标项之外的 LRU 节点。
      while (usage_bytes_ > capacity_ - charge && !entries_.empty() &&
             std::prev(entries_.end()) != found->second) {
        EvictLru();
      }

      entry.value = std::move(value);
      entry.charge = charge;
      usage_bytes_ += charge;
      entries_.splice(entries_.begin(), entries_, found->second);
      return true;
    }

    while (usage_bytes_ > capacity_ - charge) {
      EvictLru();
    }

    entries_.emplace_front(Entry{std::move(key), std::move(value), charge});
    try {
      index_.emplace(entries_.front().key, entries_.begin());
    } catch (...) {
      entries_.pop_front();
      throw;
    }
    usage_bytes_ += charge;
    return true;
  }

  // 命中时刷新为最近使用；未命中返回空指针。
  Value Lookup(const Key& key) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto found = index_.find(key);
    if (found == index_.end()) {
      return nullptr;
    }

    entries_.splice(entries_.begin(), entries_, found->second);
    return found->second->value;
  }

  bool Erase(const Key& key) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto found = index_.find(key);
    if (found == index_.end()) {
      return false;
    }

    usage_bytes_ -= found->second->charge;
    entries_.erase(found->second);
    index_.erase(found);
    return true;
  }

  void Clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    usage_bytes_ = 0;
    entries_.clear();
    index_.clear();
  }

  std::size_t Capacity() const noexcept { return capacity_; }

  std::size_t Usage() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return usage_bytes_;
  }

  std::size_t Size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return entries_.size();
  }

  static std::size_t EntryCharge(const Key& key, const Value& value) {
    const std::size_t max_size = std::numeric_limits<std::size_t>::max();
    if (key.size() > max_size - kLruEntryOverhead) {
      return max_size;
    }
    const std::size_t fixed = kLruEntryOverhead + key.size();
    if (value->size() > max_size - fixed) {
      return max_size;
    }
    return fixed + value->size();
  }

 private:
  struct Entry {
    Key key;
    Value value;
    std::size_t charge = 0;
  };

  using EntryList = std::list<Entry>;
  using EntryMap = std::unordered_map<Key, EntryList::iterator>;

  // 调用方必须持有 mutex_，且链表非空。
  void EvictLru() {
    auto victim = std::prev(entries_.end());
    usage_bytes_ -= victim->charge;
    index_.erase(victim->key);
    entries_.pop_back();
  }

  const std::size_t capacity_;
  mutable std::mutex mutex_;
  std::size_t usage_bytes_ = 0;
  EntryList entries_;
  EntryMap index_;
};

}  // namespace common_ds
