#include "internal/central_cache.h"
#include "internal/page_cache.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <vector>

namespace {

using te::mem::internal::CentralCache;
using te::mem::internal::kPageShift;
using te::mem::internal::NextObj;
using te::mem::internal::PageCache;
using te::mem::internal::SizeClass;
using te::mem::internal::Span;
using te::mem::internal::SpanList;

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

std::byte PatternByte(std::size_t object, std::size_t offset,
                      std::size_t obj_size) {
    const std::uint64_t seed =
        (static_cast<std::uint64_t>(object) << 32) ^
        (static_cast<std::uint64_t>(offset) * 0x9E3779B97F4A7C15ULL) ^
        obj_size;
    return static_cast<std::byte>(
        (seed >> ((offset & 7U) * 8U)) & 0xFFU);
}

void TestSpanSlicing(std::size_t obj_size) {
    CentralCache& central = CentralCache::GetInstance();
    SpanList& list = central.BucketList(SizeClass::Index(obj_size));
    std::unique_lock<std::mutex> lock(list.Mutex());

    Span* const span = central.GetOneSpan(list, obj_size);
    CHECK(span != nullptr);
    if (span == nullptr) {
        return;
    }
    CHECK(span->obj_size == obj_size);
    CHECK(span->use_count == 0);
    const bool acquired = list.Mutex().try_lock();
    CHECK(!acquired);
    if (acquired) {
        list.Mutex().unlock();
        list.Mutex().lock();
    }
    CHECK(central.GetOneSpan(list, obj_size) == span);

    auto* const start =
        reinterpret_cast<std::byte*>(span->page_id << kPageShift);
    const std::size_t bytes = span->num_pages << kPageShift;
    const std::size_t expected_count = bytes / obj_size;
    std::vector<std::byte*> objects;
    objects.reserve(expected_count);

    auto* current = static_cast<std::byte*>(span->free_list);
    for (std::size_t i = 0; i < expected_count && current != nullptr; ++i) {
        objects.push_back(current);
        current = static_cast<std::byte*>(NextObj(current));
    }
    CHECK(objects.size() == expected_count);
    CHECK(current == nullptr);

    const std::uintptr_t start_address =
        reinterpret_cast<std::uintptr_t>(start);
    const std::uintptr_t end_address = start_address + bytes;
    bool all_in_bounds = true;
    for (const std::byte* const object : objects) {
        const std::uintptr_t address =
            reinterpret_cast<std::uintptr_t>(object);
        all_in_bounds = all_in_bounds && address >= start_address &&
                        address <= end_address - obj_size;
        CHECK(address >= start_address);
        CHECK(address <= end_address - obj_size);
    }

    std::vector<std::byte*> ordered = objects;
    std::sort(ordered.begin(), ordered.end());
    for (std::size_t i = 1; i < ordered.size(); ++i) {
        const std::uintptr_t previous =
            reinterpret_cast<std::uintptr_t>(ordered[i - 1]);
        const std::uintptr_t object =
            reinterpret_cast<std::uintptr_t>(ordered[i]);
        CHECK(object - previous >= obj_size);
    }

    if (all_in_bounds) {
        for (std::size_t i = 0; i < objects.size(); ++i) {
            for (std::size_t offset = 0; offset < obj_size; ++offset) {
                objects[i][offset] = PatternByte(i, offset, obj_size);
            }
        }
        for (std::size_t i = 0; i < objects.size(); ++i) {
            for (std::size_t offset = 0; offset < obj_size; ++offset) {
                CHECK(objects[i][offset] ==
                      PatternByte(i, offset, obj_size));
            }
        }
    }

    list.Erase(span);
    lock.unlock();
    PageCache::GetInstance().ReleaseSpanToPageCache(span);
}

void TestSmallSizePreservesLock(std::size_t size) {
    SpanList& list = CentralCache::GetInstance().BucketList(0);
    std::unique_lock<std::mutex> lock(list.Mutex());

    CHECK(CentralCache::GetInstance().GetOneSpan(list, size) == nullptr);

    const bool acquired = list.Mutex().try_lock();
    CHECK(!acquired);
    if (acquired) {
        list.Mutex().unlock();
        list.Mutex().lock();
    }
}

}  // namespace

int main() {
    TestSpanSlicing(24);
    TestSpanSlicing(9216);
    TestSpanSlicing(64);
    TestSmallSizePreservesLock(0);
    TestSmallSizePreservesLock(4);
    return g_failures == 0 ? 0 : 1;
}
