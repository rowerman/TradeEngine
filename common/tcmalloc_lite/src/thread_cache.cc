#include "internal/thread_cache.h"

#include "internal/central_cache.h"
#include "internal/object_pool.h"

#include <algorithm>
#include <cstddef>
#include <mutex>
#include <new>

namespace te::mem::internal {
namespace {

class ThreadCachePool {
public:
    std::mutex mutex;
    ObjectPool<ThreadCache> object_pool;
};

ThreadCachePool& GetThreadCachePool() noexcept {
    alignas(ThreadCachePool) static std::byte storage[sizeof(ThreadCachePool)];
    static ThreadCachePool* instance = nullptr;
    static std::once_flag once;
    std::call_once(once, [] {
        instance = ::new (storage) ThreadCachePool();
    });
    return *instance;
}

thread_local bool tls_destroyed = false;

ThreadCache* AcquireThreadCache() noexcept {
    ThreadCachePool& storage = GetThreadCachePool();
    std::lock_guard<std::mutex> lock(storage.mutex);
    try {
        return storage.object_pool.New();
    } catch (...) {
        return nullptr;
    }
}

void ReturnThreadCache(ThreadCache* cache) noexcept {
    ThreadCachePool& storage = GetThreadCachePool();
    std::lock_guard<std::mutex> lock(storage.mutex);
    storage.object_pool.Delete(cache);
}

class ThreadCacheGuard {
public:
    ThreadCacheGuard() noexcept : cache_(AcquireThreadCache()) {}

    ~ThreadCacheGuard() noexcept {
        tls_destroyed = true;
        ThreadCache* const cache = cache_;
        cache_ = nullptr;
        if (cache == nullptr) {
            return;
        }
        cache->ReleaseAll();
        ReturnThreadCache(cache);
    }

    ThreadCache* Get() const noexcept {
        return cache_;
    }

private:
    ThreadCache* cache_;
};

std::size_t AlignedSizeForIndex(std::size_t index) noexcept {
    if (index < 16) {
        return (index + 1) * 8;
    }
    if (index < 72) {
        return 128 + (index - 15) * 16;
    }
    if (index < 128) {
        return 1024 + (index - 71) * 128;
    }
    if (index < 184) {
        return 8192 + (index - 127) * 1024;
    }
    return 65536 + (index - 183) * 8192;
}

std::size_t NormalizedAlignedSize(std::size_t size) noexcept {
    return SizeClass::RoundUp(size == 0 ? 1 : size);
}

}  // namespace

ThreadCache* GetThreadCache() noexcept {
    if (tls_destroyed) {
        return nullptr;
    }
    thread_local ThreadCacheGuard guard;
    return guard.Get();
}

bool IsThreadCacheDestroyed() noexcept {
    return tls_destroyed;
}

void ThreadCache::ReleaseAll() noexcept {
    CentralCache& central = CentralCache::GetInstance();
    for (std::size_t index = 0; index < kNumFreeLists; ++index) {
        FreeList& list = free_lists_[index];
        if (list.Empty()) {
            continue;
        }

        const std::size_t aligned_size = AlignedSizeForIndex(index);
        void* start = nullptr;
        void* end = nullptr;
        const std::size_t actual =
            list.PopRange(start, end, list.Size(), aligned_size);
        if (actual != 0) {
            central.ReleaseListToSpans(start, aligned_size);
        }
    }
}

void* ThreadCache::FetchFromCentralCache(
    std::size_t index,
    std::size_t aligned_size) noexcept {
    FreeList& list = free_lists_[index];
    const std::size_t move_size =
        SizeClass::NumMoveSize(aligned_size);
    const std::size_t batch_num =
        std::min(list.MaxSize(), move_size);

    if (batch_num == list.MaxSize() &&
        batch_num < move_size) {
        list.MaxSize() =
            std::min(list.MaxSize() * 2, move_size);
    }

    void* start = nullptr;
    void* end = nullptr;
    std::size_t actual_num = 0;
    try {
        actual_num = CentralCache::GetInstance().FetchRangeObj(
            start, end, batch_num, aligned_size);
    } catch (...) {
        return nullptr;
    }

    if (actual_num == 0) {
        return nullptr;
    }
    if (actual_num == 1) {
        return start;
    }

    list.PushRange(NextObj(start), end, actual_num - 1, aligned_size);
    return start;
}

void ThreadCache::ListTooLong(
    FreeList& list,
    std::size_t aligned_size) noexcept {
    const std::size_t max_size = list.MaxSize();
    const std::size_t return_count =
        std::max<std::size_t>(1, (max_size + 1) / 2);
    void* start = nullptr;
    void* end = nullptr;
    const std::size_t actual =
        list.PopRange(start, end, return_count, aligned_size);
    if (actual != 0) {
        CentralCache::GetInstance().ReleaseListToSpans(
            start, aligned_size);
    }

    const std::size_t move_size =
        SizeClass::NumMoveSize(aligned_size);
    if (max_size < move_size) {
        list.MaxSize() = std::min(max_size * 2, move_size);
    }
}

void* ThreadCacheAllocate(std::size_t size) noexcept {
    if (size > kMaxBytes) {
        return nullptr;
    }

    ThreadCache* const cache = GetThreadCache();
    if (cache != nullptr) {
        return cache->Allocate(size);
    }

    void* start = nullptr;
    void* end = nullptr;
    try {
        (void)CentralCache::GetInstance().FetchRangeObj(
            start, end, 1, NormalizedAlignedSize(size));
    } catch (...) {
        return nullptr;
    }
    return start;
}

void ThreadCacheDeallocate(void* ptr, std::size_t size) noexcept {
    if (ptr == nullptr || size > kMaxBytes) {
        return;
    }

    ThreadCache* const cache = GetThreadCache();
    if (cache != nullptr) {
        cache->Deallocate(ptr, size);
        return;
    }

    SetNextObj(ptr, nullptr);
    CentralCache::GetInstance().ReleaseListToSpans(
        ptr, NormalizedAlignedSize(size));
}

}  // namespace te::mem::internal
