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

}  // namespace te::mem::internal
