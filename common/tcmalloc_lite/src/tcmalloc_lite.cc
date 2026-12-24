#include "te/mem/tcmalloc_lite.h"

#include "internal/common.h"
#include "internal/page_cache.h"
#include "internal/thread_cache.h"

#include <atomic>
#include <cstdint>
#include <limits>

namespace te::mem {
namespace {

using AtomicSize = std::atomic<std::size_t>;

AtomicSize g_large_alloc_count{0};

}  // namespace

const char* Version() noexcept {
    return "0.1.0";
}

void* Allocate(std::size_t size) noexcept {
    const std::size_t effective = size == 0 ? 1 : size;
    if (effective <= internal::kMaxBytes) {
        return internal::ThreadCacheAllocate(effective);
    }

    if (effective >
        std::numeric_limits<std::size_t>::max() -
            (internal::kPageSize - 1)) {
        return nullptr;
    }
    const std::size_t num_pages =
        (effective + (internal::kPageSize - 1)) >>
        internal::kPageShift;

    internal::Span* span = nullptr;
    try {
        span = internal::PageCache::GetInstance().NewSpan(num_pages);
    } catch (...) {
        return nullptr;
    }
    if (span == nullptr) {
        return nullptr;
    }

    g_large_alloc_count.fetch_add(1, std::memory_order_relaxed);
    return reinterpret_cast<void*>(span->page_id << internal::kPageShift);
}

void* AllocateAligned(
    std::size_t size,
    std::size_t alignment) noexcept {
    if (alignment == 0 || (alignment & (alignment - 1)) != 0) {
        return nullptr;
    }

    if (alignment <= internal::kPageSize) {
        const std::size_t effective = size == 0 ? 1 : size;
        if (effective >
            std::numeric_limits<std::size_t>::max() - (alignment - 1)) {
            return nullptr;
        }
        const std::size_t aligned_size =
            (effective + (alignment - 1)) & ~(alignment - 1);
        return Allocate(aligned_size);
    }

    internal::Span* span = nullptr;
    try {
        span = internal::PageCache::GetInstance().NewAlignedLargeSpan(
            size,
            alignment);
    } catch (...) {
        return nullptr;
    }
    if (span == nullptr) {
        return nullptr;
    }

    g_large_alloc_count.fetch_add(1, std::memory_order_relaxed);
    return reinterpret_cast<void*>(span->page_id << internal::kPageShift);
}

void Deallocate(void* ptr) noexcept {
    if (ptr == nullptr) {
        return;
    }

    internal::Span* const span =
        internal::PageCache::GetInstance().MapObjectToSpan(ptr);
    if (span == nullptr) {
        return;
    }

    if (span->is_large || span->num_pages > internal::kNumPages - 1 ||
        span->obj_size == 0) {
        internal::PageCache::GetInstance().ReleaseSpanToPageCache(span);
        return;
    }

    internal::ThreadCacheDeallocate(ptr, span->obj_size);
}

void Deallocate(void* ptr, std::size_t size) noexcept {
    if (ptr == nullptr) {
        return;
    }

    const std::size_t effective = size == 0 ? 1 : size;
    if (effective <= internal::kMaxBytes) {
        internal::ThreadCacheDeallocate(ptr, effective);
        return;
    }

    Deallocate(ptr);
}

void DeallocateAligned(
    void* ptr,
    std::size_t size,
    std::size_t alignment) noexcept {
    if (ptr == nullptr) {
        return;
    }
    if (alignment == 0 || (alignment & (alignment - 1)) != 0) {
        return;
    }

    if (alignment <= internal::kPageSize) {
        const std::size_t effective = size == 0 ? 1 : size;
        if (effective >
            std::numeric_limits<std::size_t>::max() - (alignment - 1)) {
            return;
        }
        const std::size_t aligned_size =
            (effective + (alignment - 1)) & ~(alignment - 1);
        Deallocate(ptr, aligned_size);
        return;
    }

    Deallocate(ptr);
}

AllocatorStats GetStats() noexcept {
    internal::PageCache& page_cache =
        internal::PageCache::GetInstance();
    return AllocatorStats{
        internal::GetOsAllocatedBytes(),
        internal::GetOsFreedBytes(),
        g_large_alloc_count.load(std::memory_order_relaxed),
        page_cache.ActiveSpanCount(),
        page_cache.FreePageCount()};
}

}  // namespace te::mem
