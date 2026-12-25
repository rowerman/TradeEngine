#include "internal/page_cache.h"

#include <cassert>
#include <limits>
#include <mutex>
#include <new>

namespace te::mem::internal {
namespace {

void RegisterActiveSpan(PageMap& page_map, Span* span) {
    page_map.SetRange(span->page_id, span->num_pages, span);
}

void RegisterBoundarySpan(PageMap& page_map, Span* span) {
    page_map.Set(span->page_id, span);
    if (span->num_pages > 1) {
        page_map.Set(span->page_id + span->num_pages - 1, span);
    }
}

}  // namespace

PageCache& PageCache::GetInstance() noexcept {
    alignas(PageCache) static std::byte storage[sizeof(PageCache)];
    static PageCache* instance = nullptr;
    static std::once_flag once;
    std::call_once(once, [] {
        instance = ::new (storage) PageCache();
    });
    return *instance;
}

Span* PageCache::NewSpan(std::size_t k) {
    std::lock_guard<std::mutex> lock(mutex_);
    return NewSpanLocked(k);
}

Span* PageCache::NewAlignedLargeSpan(
    std::size_t size,
    std::size_t alignment) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);

    std::size_t mapped_bytes = 0;
    void* const memory =
        SystemAllocAligned(size, alignment, &mapped_bytes);
    if (memory == nullptr) {
        return nullptr;
    }

    const std::size_t num_pages = mapped_bytes / kPageSize;
    if (num_pages == 0 || mapped_bytes % kPageSize != 0) {
        SystemFreeBytes(memory, mapped_bytes);
        return nullptr;
    }

    Span* span = nullptr;
    try {
        span = NewSpanMetadataLocked();
    } catch (...) {
        SystemFree(memory, num_pages);
        return nullptr;
    }
    if (span == nullptr) {
        SystemFree(memory, num_pages);
        return nullptr;
    }

    span->page_id = reinterpret_cast<PageId>(memory) >> kPageShift;
    span->num_pages = num_pages;
    span->is_used = true;
    span->is_large = true;

    const PageId first_page = span->page_id;
    const PageId last_page = first_page + num_pages - 1;
    bool registered = page_map_.TrySet(first_page, span);
    if (registered && last_page != first_page) {
        registered = page_map_.TrySet(last_page, span);
    }
    if (!registered) {
        page_map_.Erase(first_page);
        DeleteSpanMetadataLocked(span);
        SystemFree(memory, num_pages);
        return nullptr;
    }

    ++active_spans_;
    return span;
}

void PageCache::ReleaseSpanToPageCache(Span* span) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    ReleaseSpanToPageCacheLocked(span);
}

Span* PageCache::MapObjectToSpan(void* obj) noexcept {
    if (obj == nullptr) {
        return nullptr;
    }

    const std::uintptr_t address =
        reinterpret_cast<std::uintptr_t>(obj);
    if ((address >> RadixPageMap::kAddressBits) != 0) {
        return nullptr;
    }

    const PageId id = address >> kPageShift;
    return page_map_.Get(id);
}

std::mutex& PageCache::Mutex() noexcept {
    return mutex_;
}

std::size_t PageCache::ActiveSpanCount() noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return active_spans_;
}

std::size_t PageCache::FreePageCount() noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return free_pages_;
}

Span* PageCache::SplitSpanLocked(Span* free_span, std::size_t k) {
    assert(free_span != nullptr);
    assert(k > 0);
    assert(k < free_span->num_pages);
    assert(free_span->num_pages < kNumPages);

    if (!page_map_.PrepareRange(free_span->page_id, free_span->num_pages)) {
        return nullptr;
    }

    Span* const span = NewSpanMetadataLocked();
    if (span == nullptr) {
        return nullptr;
    }

    span->page_id = free_span->page_id;
    span->num_pages = k;
    span->is_used = true;
    span->is_large = false;

    free_span->page_id += k;
    free_span->num_pages -= k;
    free_span->is_used = false;
    free_span->is_large = false;

    span_lists_[free_span->num_pages].PushFront(free_span);
    RegisterBoundarySpan(page_map_, free_span);
    RegisterActiveSpan(page_map_, span);
    return span;
}

Span* PageCache::NewSpanLocked(std::size_t k) {
    if (k == 0) {
        return nullptr;
    }

    if (k > kNumPages - 1) {
        void* const memory = SystemAlloc(k);
        if (memory == nullptr) {
            return nullptr;
        }

        Span* const span = NewSpanMetadataLocked();
        if (span == nullptr) {
            SystemFree(memory, k);
            return nullptr;
        }

        span->page_id = reinterpret_cast<PageId>(memory) >> kPageShift;
        span->num_pages = k;
        span->is_used = true;
        span->is_large = true;
        bool registered = page_map_.TrySet(span->page_id, span);
        if (registered && span->num_pages > 1) {
            registered = page_map_.TrySet(
                span->page_id + span->num_pages - 1, span);
        }
        if (!registered) {
            page_map_.Erase(span->page_id);
            DeleteSpanMetadataLocked(span);
            SystemFree(memory, k);
            return nullptr;
        }
        ++active_spans_;
        return span;
    }

    if (!span_lists_[k].Empty()) {
        Span* const span = span_lists_[k].PopFront();
        span->is_used = true;
        span->is_large = false;
        RegisterActiveSpan(page_map_, span);
        ++active_spans_;
        free_pages_ -= k;
        return span;
    }

    for (std::size_t i = k + 1; i < kNumPages; ++i) {
        if (span_lists_[i].Empty()) {
            continue;
        }

        Span* const big_span = span_lists_[i].PopFront();
        Span* const span = SplitSpanLocked(big_span, k);
        if (span == nullptr) {
            span_lists_[i].PushFront(big_span);
            return nullptr;
        }

        ++active_spans_;
        free_pages_ -= k;
        return span;
    }

    constexpr std::size_t kRefillPages = kNumPages - 1;
    void* const memory = SystemAlloc(kRefillPages);
    if (memory == nullptr) {
        return nullptr;
    }

    Span* const big_span = NewSpanMetadataLocked();
    if (big_span == nullptr) {
        SystemFree(memory, kRefillPages);
        return nullptr;
    }

    big_span->page_id = reinterpret_cast<PageId>(memory) >> kPageShift;
    big_span->num_pages = kRefillPages;
    big_span->is_used = false;
    big_span->is_large = false;

    if (k == kRefillPages) {
        big_span->is_used = true;
        if (!page_map_.TrySetRange(
                big_span->page_id, big_span->num_pages, big_span)) {
            page_map_.EraseRange(big_span->page_id, big_span->num_pages);
            DeleteSpanMetadataLocked(big_span);
            SystemFree(memory, kRefillPages);
            return nullptr;
        }
        ++active_spans_;
        return big_span;
    }

    Span* const span = SplitSpanLocked(big_span, k);
    if (span == nullptr) {
        DeleteSpanMetadataLocked(big_span);
        SystemFree(memory, kRefillPages);
        return nullptr;
    }

    ++active_spans_;
    free_pages_ += kRefillPages - k;
    return span;
}

void PageCache::ReleaseSpanToPageCacheLocked(Span* span) noexcept {
    if (span == nullptr) {
        return;
    }
    assert(span->num_pages > 0);
    assert(span->is_used);
    if (span->num_pages == 0 || !span->is_used) {
        return;
    }

    if (span->num_pages > kNumPages - 1 || span->is_large) {
        void* const ptr =
            reinterpret_cast<void*>(span->page_id << kPageShift);
        const std::size_t num_pages = span->num_pages;
        page_map_.Erase(span->page_id);
        if (num_pages > 1) {
            page_map_.Erase(span->page_id + num_pages - 1);
        }
        DeleteSpanMetadataLocked(span);
        SystemFree(ptr, num_pages);
        --active_spans_;
        return;
    }

    --active_spans_;
    span->obj_size = 0;
    span->use_count = 0;
    span->free_list = nullptr;
    span->is_large = false;
    span->is_used = false;
    if (span->num_pages > 2) {
        page_map_.EraseRange(span->page_id + 1, span->num_pages - 2);
    }

    PageId merged_first = span->page_id;
    PageId merged_last = span->page_id + span->num_pages - 1;

    while (merged_first > 0) {
        const PageId prev_id = merged_first - 1;
        Span* const prev_span = page_map_.Get(prev_id);
        if (prev_span == nullptr || prev_span->is_used ||
            prev_span->is_large) {
            break;
        }
        if (prev_span->num_pages + span->num_pages > kNumPages - 1) {
            break;
        }
        if (prev_span->page_id + prev_span->num_pages != merged_first) {
            break;
        }

        if (merged_first != merged_last) {
            page_map_.Erase(merged_first);
        }
        if (prev_id != prev_span->page_id) {
            page_map_.Erase(prev_id);
        }
        span_lists_[prev_span->num_pages].Erase(prev_span);
        free_pages_ -= prev_span->num_pages;
        merged_first = prev_span->page_id;
        span->page_id = merged_first;
        span->num_pages += prev_span->num_pages;
        DeleteSpanMetadataLocked(prev_span);
    }

    while (merged_first <=
           std::numeric_limits<PageId>::max() - span->num_pages) {
        const PageId next_id = merged_first + span->num_pages;
        Span* const next_span = page_map_.Get(next_id);
        if (next_span == nullptr || next_span->is_used ||
            next_span->is_large) {
            break;
        }
        if (span->num_pages + next_span->num_pages > kNumPages - 1) {
            break;
        }
        if (next_span->page_id != next_id) {
            break;
        }

        const PageId old_end = next_id - 1;
        const PageId next_last = next_id + next_span->num_pages - 1;
        if (old_end != merged_first) {
            page_map_.Erase(old_end);
        }
        if (next_id != next_last) {
            page_map_.Erase(next_id);
        }
        span_lists_[next_span->num_pages].Erase(next_span);
        free_pages_ -= next_span->num_pages;
        span->num_pages += next_span->num_pages;
        merged_last = next_last;
        DeleteSpanMetadataLocked(next_span);
    }

    span_lists_[span->num_pages].PushFront(span);
    page_map_.UpdateExisting(merged_first, span);
    if (merged_last != merged_first) {
        page_map_.UpdateExisting(merged_last, span);
    }
    free_pages_ += span->num_pages;
}

}  // namespace te::mem::internal
