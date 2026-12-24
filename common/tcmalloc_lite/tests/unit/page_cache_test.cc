#include "internal/page_cache.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <thread>
#include <vector>

namespace {

using te::mem::internal::GetOsAllocatedBytes;
using te::mem::internal::kNumPages;
using te::mem::internal::kPageShift;
using te::mem::internal::kPageSize;
using te::mem::internal::PageCache;
using te::mem::internal::Span;

int g_failures = 0;

void FailingCheck(const char* file, int line, const char* expression) {
    std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", file, line, expression);
    ++g_failures;
}

#define CHECK(condition)                                                       \
    do {                                                                       \
        if (!(condition)) {                                                    \
            FailingCheck(__FILE__, __LINE__, #condition);                      \
        }                                                                      \
    } while (false)

void* SpanAddress(const Span* span) {
    return reinterpret_cast<void*>(span->page_id << kPageShift);
}

void CheckWritablePages(const Span* span) {
    auto* const bytes = static_cast<std::byte*>(SpanAddress(span));
    for (std::size_t page = 0; page < span->num_pages; ++page) {
        const std::byte value =
            static_cast<std::byte>((span->page_id + page) & 0xFFU);
        bytes[page * kPageSize] = value;
        bytes[(page + 1) * kPageSize - 1] = value;
        CHECK(bytes[page * kPageSize] == value);
        CHECK(bytes[(page + 1) * kPageSize - 1] == value);
    }
}

void CheckAllPagesMapTo(PageCache& page_cache, const Span* span) {
    auto* const bytes = static_cast<std::byte*>(SpanAddress(span));
    const std::size_t size = span->num_pages * kPageSize;
    const std::size_t middle = span->num_pages / 2 * kPageSize + kPageSize / 2;

    CHECK(page_cache.MapObjectToSpan(bytes) == span);
    CHECK(page_cache.MapObjectToSpan(bytes + middle) == span);
    CHECK(page_cache.MapObjectToSpan(bytes + size - 1) == span);
}

std::size_t ActiveSpanCount(PageCache& page_cache) {
    std::lock_guard<std::mutex> lock(page_cache.Mutex());
    return page_cache.ActiveSpanCountLocked();
}

std::size_t FreePageCount(PageCache& page_cache) {
    std::lock_guard<std::mutex> lock(page_cache.Mutex());
    return page_cache.FreePageCountLocked();
}

bool IsFreeBucketEmpty(PageCache& page_cache, std::size_t k) {
    std::lock_guard<std::mutex> lock(page_cache.Mutex());
    return page_cache.IsFreeBucketEmptyLocked(k);
}

void CheckNoOverlaps(std::vector<const Span*>* spans) {
    std::sort(
        spans->begin(),
        spans->end(),
        [](const Span* left, const Span* right) {
            return left->page_id < right->page_id;
        });
    for (std::size_t i = 1; i < spans->size(); ++i) {
        const Span* const previous = (*spans)[i - 1];
        const Span* const current = (*spans)[i];
        CHECK(previous->page_id + previous->num_pages <= current->page_id);
    }
}

void TestRejectZeroAndRefillSplit(PageCache& page_cache) {
    const std::size_t initial_os_bytes = GetOsAllocatedBytes();
    const std::size_t initial_active = ActiveSpanCount(page_cache);
    const std::size_t initial_free_pages = FreePageCount(page_cache);

    CHECK(page_cache.NewSpan(0) == nullptr);
    CHECK(GetOsAllocatedBytes() == initial_os_bytes);
    CHECK(ActiveSpanCount(page_cache) == initial_active);
    CHECK(FreePageCount(page_cache) == initial_free_pages);

    Span* const span = page_cache.NewSpan(4);
    CHECK(span != nullptr);
    if (span == nullptr) {
        return;
    }

    CHECK(span->num_pages == 4);
    CHECK(span->is_used);
    CHECK(!span->is_large);
    CHECK(initial_free_pages == 0);
    CHECK(GetOsAllocatedBytes() - initial_os_bytes >=
          (kNumPages - 1) * kPageSize);
    CHECK(ActiveSpanCount(page_cache) == initial_active + 1);
    CHECK(FreePageCount(page_cache) == initial_free_pages + 124);
    CHECK(!IsFreeBucketEmpty(page_cache, 124));
    CHECK(IsFreeBucketEmpty(page_cache, 128));
    CheckWritablePages(span);
}

void TestCrossBucketSplit(PageCache& page_cache) {
    const std::size_t initial_os_bytes = GetOsAllocatedBytes();
    const std::size_t initial_active = ActiveSpanCount(page_cache);
    const std::size_t initial_free_pages = FreePageCount(page_cache);
    const std::array<std::size_t, 3> requests{1, 7, 32};
    std::vector<const Span*> spans;
    spans.reserve(requests.size());

    for (const std::size_t request : requests) {
        Span* const span = page_cache.NewSpan(request);
        CHECK(span != nullptr);
        if (span == nullptr) {
            return;
        }
        CHECK(span->num_pages == request);
        CHECK(span->is_used);
        CheckWritablePages(span);
        spans.push_back(span);
    }

    CheckNoOverlaps(&spans);
    CHECK(GetOsAllocatedBytes() == initial_os_bytes);
    CHECK(ActiveSpanCount(page_cache) == initial_active + requests.size());
    CHECK(FreePageCount(page_cache) ==
          initial_free_pages - 1 - 7 - 32);
}

void TestExactBucketHit(PageCache& page_cache) {
    CHECK(!IsFreeBucketEmpty(page_cache, 84));
    const std::size_t initial_os_bytes = GetOsAllocatedBytes();
    const std::size_t initial_active = ActiveSpanCount(page_cache);
    const std::size_t initial_free_pages = FreePageCount(page_cache);

    Span* const span = page_cache.NewSpan(84);
    CHECK(span != nullptr);
    if (span == nullptr) {
        return;
    }

    CHECK(span->num_pages == 84);
    CHECK(span->is_used);
    CHECK(GetOsAllocatedBytes() == initial_os_bytes);
    CHECK(ActiveSpanCount(page_cache) == initial_active + 1);
    CHECK(FreePageCount(page_cache) == initial_free_pages - 84);
    CHECK(IsFreeBucketEmpty(page_cache, 84));
    CheckWritablePages(span);
}

void TestFullPageReverseLookup(PageCache& page_cache) {
    std::vector<const Span*> spans;
    spans.reserve(kNumPages - 1);

    for (std::size_t k = 1; k < kNumPages; ++k) {
        Span* const span = page_cache.NewSpan(k);
        CHECK(span != nullptr);
        if (span == nullptr) {
            return;
        }

        CHECK(span->num_pages == k);
        CHECK(span->is_used);
        CHECK(!span->is_large);
        CheckAllPagesMapTo(page_cache, span);
        CheckWritablePages(span);
        spans.push_back(span);
    }

    CheckNoOverlaps(&spans);
}

void TestLargeSpan(PageCache& page_cache) {
    constexpr std::size_t kLargePages = kNumPages;
    const std::size_t initial_os_bytes = GetOsAllocatedBytes();
    const std::size_t initial_active = ActiveSpanCount(page_cache);
    const std::size_t initial_free_pages = FreePageCount(page_cache);

    Span* const span = page_cache.NewSpan(kLargePages);
    CHECK(span != nullptr);
    if (span == nullptr) {
        return;
    }

    CHECK(span->num_pages == kLargePages);
    CHECK(span->is_used);
    CHECK(span->is_large);
    CHECK(GetOsAllocatedBytes() - initial_os_bytes ==
          kLargePages * kPageSize);
    CHECK(ActiveSpanCount(page_cache) == initial_active + 1);
    CHECK(FreePageCount(page_cache) == initial_free_pages);
    CheckWritablePages(span);

    auto* const bytes = static_cast<std::byte*>(SpanAddress(span));
    CHECK(page_cache.MapObjectToSpan(bytes) == span);
    CHECK(page_cache.MapObjectToSpan(
              bytes + kLargePages * kPageSize - 1) == span);
}

void TestConcurrentAllocation(PageCache& page_cache) {
    constexpr std::size_t kThreadCount = 4;
    constexpr std::size_t kSpansPerThread = 24;
    std::array<std::vector<Span*>, kThreadCount> allocated;
    std::array<std::thread, kThreadCount> threads;

    for (std::size_t thread_index = 0; thread_index < kThreadCount;
         ++thread_index) {
        threads[thread_index] = std::thread(
            [&page_cache, &allocated, thread_index] {
                auto& spans = allocated[thread_index];
                spans.reserve(kSpansPerThread);
                for (std::size_t i = 0; i < kSpansPerThread; ++i) {
                    const std::size_t request =
                        ((thread_index + 1) * (i + 5) * 7) % 32 + 1;
                    Span* const span = page_cache.NewSpan(request);
                    if (span != nullptr) {
                        spans.push_back(span);
                    }
                }
            });
    }
    for (std::thread& thread : threads) {
        thread.join();
    }

    std::vector<const Span*> spans;
    spans.reserve(kThreadCount * kSpansPerThread);
    for (const auto& thread_spans : allocated) {
        CHECK(thread_spans.size() == kSpansPerThread);
        spans.insert(
            spans.end(),
            thread_spans.begin(),
            thread_spans.end());
    }
    CHECK(spans.size() == kThreadCount * kSpansPerThread);
    CheckNoOverlaps(&spans);

    for (const Span* const span : spans) {
        CheckAllPagesMapTo(page_cache, span);
    }
}

}  // namespace

int main() {
    PageCache& page_cache = PageCache::GetInstance();
    TestRejectZeroAndRefillSplit(page_cache);
    TestCrossBucketSplit(page_cache);
    TestExactBucketHit(page_cache);
    TestFullPageReverseLookup(page_cache);
    TestLargeSpan(page_cache);
    TestConcurrentAllocation(page_cache);
    return g_failures == 0 ? 0 : 1;
}
