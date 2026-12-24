#include "internal/page_cache.h"

#include <cassert>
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

Span* PageCache::MapObjectToSpan(void* obj) noexcept {
    if (obj == nullptr) {
        return nullptr;
    }

    const PageId id = reinterpret_cast<std::uintptr_t>(obj) >> kPageShift;
    std::lock_guard<std::mutex> lock(mutex_);
    return page_map_.Get(id);
}

std::mutex& PageCache::Mutex() noexcept {
    return mutex_;
}

Span* PageCache::SplitSpanLocked(Span* free_span, std::size_t k) {
    assert(free_span != nullptr);
    assert(k > 0);
    assert(k < free_span->num_pages);
    assert(free_span->num_pages < kNumPages);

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
        RegisterBoundarySpan(page_map_, span);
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
        RegisterActiveSpan(page_map_, big_span);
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

}  // namespace te::mem::internal
