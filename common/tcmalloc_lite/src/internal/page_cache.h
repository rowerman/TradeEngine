#ifndef TE_MEM_INTERNAL_PAGE_CACHE_H_
#define TE_MEM_INTERNAL_PAGE_CACHE_H_

#include "internal/common.h"
#include "internal/object_pool.h"
#include "internal/page_map.h"

#include <cstddef>
#include <cstdint>
#include <mutex>

namespace te::mem::internal {

class PageCache {
public:
    static PageCache& GetInstance() noexcept;

    Span* NewSpan(std::size_t k);
    Span* NewAlignedLargeSpan(
        std::size_t size,
        std::size_t alignment) noexcept;
    void ReleaseSpanToPageCache(Span* span) noexcept;
    Span* MapObjectToSpan(void* obj) noexcept;
    std::mutex& Mutex() noexcept;

    Span* NewSpanLocked(std::size_t k);
    void ReleaseSpanToPageCacheLocked(Span* span) noexcept;
    std::size_t ActiveSpanCount() noexcept;
    std::size_t FreePageCount() noexcept;

    std::size_t ActiveSpanCountLocked() const noexcept {
        return active_spans_;
    }

    std::size_t FreePageCountLocked() const noexcept {
        return free_pages_;
    }

    bool IsFreeBucketEmptyLocked(std::size_t k) const noexcept {
        return k == 0 || k >= kNumPages || span_lists_[k].Empty();
    }

    PageCache(const PageCache&) = delete;
    PageCache& operator=(const PageCache&) = delete;
    PageCache(PageCache&&) = delete;
    PageCache& operator=(PageCache&&) = delete;

private:
    PageCache() noexcept = default;
    ~PageCache() = default;

    Span* SplitSpanLocked(Span* free_span, std::size_t k);
    Span* NewSpanMetadataLocked() {
        return span_pool_.New();
    }
    void DeleteSpanMetadataLocked(Span* span) noexcept {
        span_pool_.Delete(span);
    }

    ObjectPool<Span> span_pool_;
    SpanList span_lists_[kNumPages];
    std::mutex mutex_;
    PageMap page_map_;
    std::size_t active_spans_{0};
    std::size_t free_pages_{0};
};

}  // namespace te::mem::internal

#endif  // TE_MEM_INTERNAL_PAGE_CACHE_H_
