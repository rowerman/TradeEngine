#ifndef TE_MEM_INTERNAL_THREAD_CACHE_H_
#define TE_MEM_INTERNAL_THREAD_CACHE_H_

#include "internal/common.h"

#include <cstddef>

namespace te::mem::internal {

class ThreadCache {
public:
    ThreadCache() noexcept = default;
    ~ThreadCache() noexcept = default;

    ThreadCache(const ThreadCache&) = delete;
    ThreadCache& operator=(const ThreadCache&) = delete;
    ThreadCache(ThreadCache&&) = delete;
    ThreadCache& operator=(ThreadCache&&) = delete;

    void* Allocate(std::size_t size) noexcept {
        if (size > kMaxBytes) {
            return nullptr;
        }

        const std::size_t aligned_size =
            SizeClass::RoundUp(size == 0 ? 1 : size);
        const std::size_t index = SizeClass::Index(aligned_size);
        void* const object = free_lists_[index].Pop(aligned_size);
        if (object != nullptr) {
            return object;
        }
        return FetchFromCentralCache(index, aligned_size);
    }

    void Deallocate(void* ptr, std::size_t size) noexcept {
        if (ptr == nullptr || size > kMaxBytes) {
            return;
        }

        const std::size_t aligned_size =
            SizeClass::RoundUp(size == 0 ? 1 : size);
        const std::size_t index = SizeClass::Index(aligned_size);
        FreeList& list = free_lists_[index];
        list.Push(ptr, aligned_size);
        if (list.Size() >= list.MaxSize()) {
            ListTooLong(list, aligned_size);
        }
    }

    void ReleaseAll() noexcept;

    std::size_t FreeListMaxSize(std::size_t size) const noexcept {
        if (size > kMaxBytes) {
            return 0;
        }
        return free_lists_[SizeClass::Index(size)].MaxSize();
    }

    std::size_t FreeListSize(std::size_t size) const noexcept {
        if (size > kMaxBytes) {
            return 0;
        }
        return free_lists_[SizeClass::Index(size)].Size();
    }

private:
    void* FetchFromCentralCache(std::size_t index,
                                std::size_t aligned_size) noexcept;
    void ListTooLong(FreeList& list,
                     std::size_t aligned_size) noexcept;

    FreeList free_lists_[kNumFreeLists];
};

ThreadCache* GetThreadCache() noexcept;
bool IsThreadCacheDestroyed() noexcept;

void* ThreadCacheAllocate(std::size_t size) noexcept;
void ThreadCacheDeallocate(void* ptr, std::size_t size) noexcept;

}  // namespace te::mem::internal

#endif  // TE_MEM_INTERNAL_THREAD_CACHE_H_
