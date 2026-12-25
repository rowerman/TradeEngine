#include "internal/central_cache.h"

#include "internal/page_cache.h"

#include <mutex>
#include <new>

namespace te::mem::internal {

CentralCache& CentralCache::GetInstance() noexcept {
    alignas(CentralCache) static std::byte storage[sizeof(CentralCache)];
    static CentralCache* instance = nullptr;
    static std::once_flag once;
    std::call_once(once, [] {
        instance = ::new (storage) CentralCache();
    });
    return *instance;
}

Span* CentralCache::GetOneSpan(SpanList& list, std::size_t size) {
    if (size < sizeof(void*)) {
        return nullptr;
    }

    const std::size_t obj_size = size;
    for (Span* span = list.Begin(); span != list.End(); span = span->next) {
        if (span->free_list != nullptr) {
            return span;
        }
    }

    struct RelockGuard {
        explicit RelockGuard(std::mutex& mutex) noexcept : mutex_(mutex) {
            mutex_.unlock();
        }

        ~RelockGuard() {
            mutex_.lock();
        }

        RelockGuard(const RelockGuard&) = delete;
        RelockGuard& operator=(const RelockGuard&) = delete;
        RelockGuard(RelockGuard&&) = delete;
        RelockGuard& operator=(RelockGuard&&) = delete;

        std::mutex& mutex_;
    };

    Span* span = nullptr;
    {
        RelockGuard relock(list.Mutex());
        span =
            PageCache::GetInstance().NewSpan(SizeClass::NumMovePage(obj_size));
        if (span == nullptr) {
            return nullptr;
        }

        auto* const start =
            reinterpret_cast<std::byte*>(span->page_id << kPageShift);
        const std::size_t bytes = span->num_pages << kPageShift;
        const std::size_t obj_count = bytes / obj_size;
        if (obj_count == 0) {
            PageCache::GetInstance().ReleaseSpanToPageCache(span);
            return nullptr;
        }

        span->free_list = start;
        std::byte* current = start;
        for (std::size_t i = 1; i < obj_count; ++i) {
            std::byte* const next = current + obj_size;
            SetNextObj(current, next);
            current = next;
        }
        SetNextObj(current, nullptr);
        span->obj_size = obj_size;
        span->use_count = 0;
    }

    list.PushFront(span);
    return span;
}

std::size_t CentralCache::FetchRangeObj(void*& start, void*& end,
                                        std::size_t batch_num,
                                        std::size_t size) {
    start = nullptr;
    end = nullptr;
    if (batch_num == 0 || size == 0 || size > kMaxBytes) {
        return 0;
    }

    const std::size_t aligned_size = SizeClass::RoundUp(size);
    const std::size_t index = SizeClass::Index(aligned_size);
    std::lock_guard<std::mutex> lock(span_lists_[index].Mutex());

    Span* const span =
        GetOneSpan(span_lists_[index], aligned_size);
    if (span == nullptr || span->free_list == nullptr) {
        return 0;
    }

    start = span->free_list;
    end = start;
    std::size_t actual_num = 1;
    while (actual_num < batch_num && NextObj(end) != nullptr) {
        end = NextObj(end);
        ++actual_num;
    }

    span->free_list = NextObj(end);
    SetNextObj(end, nullptr);
    span->use_count += actual_num;
    return actual_num;
}

void CentralCache::ReleaseListToSpans(void* start,
                                      std::size_t size) noexcept {
    if (start == nullptr || size == 0 || size > kMaxBytes) {
        return;
    }

    const std::size_t aligned_size = SizeClass::RoundUp(size);
    const std::size_t index = SizeClass::Index(aligned_size);
    SpanList& list = span_lists_[index];
    Span* empty_spans = nullptr;
    {
        std::lock_guard<std::mutex> lock(list.Mutex());

        while (start != nullptr) {
            void* const next = NextObj(start);
            Span* const span =
                PageCache::GetInstance().MapObjectToSpan(start);
            assert(span != nullptr);
            if (span == nullptr) {
                start = next;
                continue;
            }

            assert(span->use_count > 0);
            if (span->use_count == 0) {
                start = next;
                continue;
            }

            SetNextObj(start, span->free_list);
            span->free_list = start;
            --span->use_count;

            if (span->use_count == 0) {
                list.Erase(span);
                span->free_list = nullptr;
                span->prev = nullptr;
                span->next = empty_spans;
                empty_spans = span;
            }

            start = next;
        }
    }

    PageCache& page_cache = PageCache::GetInstance();
    while (empty_spans != nullptr) {
        Span* const next_span = empty_spans->next;
        empty_spans->next = nullptr;
        page_cache.ReleaseSpanToPageCache(empty_spans);
        empty_spans = next_span;
    }
}

}  // namespace te::mem::internal
