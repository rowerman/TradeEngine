#include "internal/central_cache.h"
#include "internal/page_cache.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <map>
#include <mutex>
#include <random>
#include <thread>
#include <vector>

namespace {

using te::mem::internal::CentralCache;
using te::mem::internal::kMaxBytes;
using te::mem::internal::kPageShift;
using te::mem::internal::NextObj;
using te::mem::internal::PageCache;
using te::mem::internal::SetNextObj;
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

std::size_t ActiveSpanCount() {
    PageCache& page_cache = PageCache::GetInstance();
    std::lock_guard<std::mutex> lock(page_cache.Mutex());
    return page_cache.ActiveSpanCountLocked();
}

bool IsMutexLockedByAnotherThread(std::mutex& mutex) {
    std::atomic<bool> acquired{false};
    std::thread observer([&] {
        if (mutex.try_lock()) {
            acquired.store(true);
            mutex.unlock();
        }
    });
    observer.join();
    return !acquired.load();
}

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
    CHECK(IsMutexLockedByAnotherThread(list.Mutex()));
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
    CHECK(IsMutexLockedByAnotherThread(list.Mutex()));
}

void TestRangeRoundTrip(std::size_t size) {
    CentralCache& central = CentralCache::GetInstance();
    const std::size_t baseline = ActiveSpanCount();
    void* start = reinterpret_cast<void*>(std::uintptr_t{1});
    void* end = reinterpret_cast<void*>(std::uintptr_t{1});

    const std::size_t actual =
        central.FetchRangeObj(start, end, 3, size);
    CHECK(actual == 3);
    if (actual == 0) {
        return;
    }

    void* current = start;
    for (std::size_t i = 0; i < actual; ++i) {
        CHECK(current != nullptr);
        if (current == nullptr) {
            return;
        }
        if (i + 1 == actual) {
            CHECK(current == end);
            CHECK(NextObj(current) == nullptr);
        } else {
            current = NextObj(current);
        }
    }

    Span* const span =
        PageCache::GetInstance().MapObjectToSpan(start);
    CHECK(span != nullptr);
    if (span == nullptr) {
        return;
    }
    CHECK(span->use_count == actual);
    current = start;
    for (std::size_t i = 0; i < actual; ++i) {
        CHECK(PageCache::GetInstance().MapObjectToSpan(current) == span);
        current = NextObj(current);
    }

    central.ReleaseListToSpans(start, size);
    CHECK(span->use_count == 0);
    CHECK(ActiveSpanCount() == baseline);
}

void TestPartialRange() {
    CentralCache& central = CentralCache::GetInstance();
    const std::size_t baseline = ActiveSpanCount();
    constexpr std::size_t kSize = 64;
    void* first_start = nullptr;
    void* first_end = nullptr;
    CHECK(central.FetchRangeObj(first_start, first_end, 2, kSize) == 2);
    CHECK(first_start != nullptr);
    CHECK(NextObj(first_end) == nullptr);

    void* rest_start = nullptr;
    void* rest_end = nullptr;
    const std::size_t request = std::numeric_limits<std::size_t>::max();
    const std::size_t rest_count =
        central.FetchRangeObj(rest_start, rest_end, request, kSize);
    CHECK(rest_count > 0);
    CHECK(rest_count < request);
    CHECK(rest_start != nullptr);
    CHECK(NextObj(rest_end) == nullptr);
    if (rest_start == nullptr) {
        return;
    }

    Span* const span =
        PageCache::GetInstance().MapObjectToSpan(rest_start);
    CHECK(span != nullptr);
    if (span == nullptr) {
        return;
    }
    CHECK(span->use_count == rest_count + 2);

    central.ReleaseListToSpans(first_start, kSize);
    CHECK(span->use_count == rest_count);
    central.ReleaseListToSpans(rest_start, kSize);
    CHECK(span->use_count == 0);
    CHECK(ActiveSpanCount() == baseline);
}

void TestInvalidInputs() {
    CentralCache& central = CentralCache::GetInstance();
    void* start = reinterpret_cast<void*>(std::uintptr_t{1});
    void* end = reinterpret_cast<void*>(std::uintptr_t{1});

    CHECK(central.FetchRangeObj(start, end, 0, 64) == 0);
    CHECK(start == nullptr);
    CHECK(end == nullptr);

    start = reinterpret_cast<void*>(std::uintptr_t{1});
    end = reinterpret_cast<void*>(std::uintptr_t{1});
    CHECK(central.FetchRangeObj(start, end, 1, 0) == 0);
    CHECK(start == nullptr);
    CHECK(end == nullptr);

    start = reinterpret_cast<void*>(std::uintptr_t{1});
    end = reinterpret_cast<void*>(std::uintptr_t{1});
    CHECK(central.FetchRangeObj(start, end, 1, kMaxBytes + 1) == 0);
    CHECK(start == nullptr);
    CHECK(end == nullptr);

    central.ReleaseListToSpans(nullptr, 64);
    central.ReleaseListToSpans(reinterpret_cast<void*>(std::uintptr_t{1}),
                               0);
    central.ReleaseListToSpans(reinterpret_cast<void*>(std::uintptr_t{1}),
                               kMaxBytes + 1);
}

class Barrier {
public:
    explicit Barrier(std::size_t count) : count_(count) {}

    void Wait() {
        std::unique_lock<std::mutex> lock(mutex_);
        const std::size_t generation = generation_;
        if (++arrived_ == count_) {
            arrived_ = 0;
            ++generation_;
            condition_.notify_all();
            return;
        }
        condition_.wait(lock, [&] { return generation_ != generation; });
    }

private:
    const std::size_t count_;
    std::size_t arrived_{0};
    std::size_t generation_{0};
    std::mutex mutex_;
    std::condition_variable condition_;
};

void TestConcurrentFetchAndRelease() {
    constexpr std::size_t kThreadCount = 4;
    constexpr std::size_t kRounds = 32;
    constexpr std::size_t kCallsPerRound = 8;
    constexpr std::size_t kBatchSize = 32;
    constexpr std::size_t kSize = 64;

    CentralCache& central = CentralCache::GetInstance();
    const std::size_t baseline = ActiveSpanCount();
    std::array<std::vector<void*>, kThreadCount> fetched;
    std::array<std::vector<void*>, kThreadCount> release_inputs;
    Barrier barrier(kThreadCount);
    std::atomic<bool> failed{false};
    std::atomic<bool> cross_span_release_seen{false};
    std::array<std::thread, kThreadCount> threads;

    for (std::size_t thread_index = 0;
         thread_index < kThreadCount; ++thread_index) {
        threads[thread_index] = std::thread([&, thread_index] {
            std::mt19937 generator(
                static_cast<std::uint32_t>(0x9E3779B9U + thread_index));
            for (std::size_t round = 0; round < kRounds; ++round) {
                barrier.Wait();
                if (thread_index == 0) {
                    for (auto& objects : fetched) {
                        objects.clear();
                    }
                    for (auto& objects : release_inputs) {
                        objects.clear();
                    }
                }
                barrier.Wait();

                for (std::size_t call = 0;
                     call < kCallsPerRound; ++call) {
                    void* start = nullptr;
                    void* end = nullptr;
                    const std::size_t actual = central.FetchRangeObj(
                        start, end, kBatchSize, kSize);
                    if (actual == 0) {
                        failed.store(true);
                        continue;
                    }

                    void* current = start;
                    for (std::size_t i = 0; i < actual; ++i) {
                        if (current == nullptr) {
                            failed.store(true);
                            break;
                        }
                        fetched[thread_index].push_back(current);
                        if (i + 1 == actual) {
                            if (current != end ||
                                NextObj(current) != nullptr) {
                                failed.store(true);
                            }
                        } else {
                            current = NextObj(current);
                        }
                    }
                }

                barrier.Wait();
                if (thread_index == 0) {
                    std::map<Span*, std::vector<void*>> spans;
                    for (const auto& objects : fetched) {
                        for (void* object : objects) {
                            Span* const span = PageCache::GetInstance()
                                                   .MapObjectToSpan(object);
                            if (span == nullptr) {
                                failed.store(true);
                                continue;
                            }
                            spans[span].push_back(object);
                        }
                    }
                    cross_span_release_seen.store(
                        cross_span_release_seen.load() ||
                        spans.size() > 1);
                    for (auto& entry : spans) {
                        auto& objects = entry.second;
                        for (std::size_t i = 0; i < objects.size(); ++i) {
                            release_inputs[i % kThreadCount].push_back(
                                objects[i]);
                        }
                    }
                }
                barrier.Wait();

                std::vector<void*> objects = release_inputs[thread_index];
                if (objects.empty()) {
                    failed.store(true);
                } else {
                    std::shuffle(objects.begin(), objects.end(), generator);
                    for (std::size_t i = 0; i < objects.size(); ++i) {
                        SetNextObj(
                            objects[i],
                            i + 1 < objects.size() ? objects[i + 1]
                                                   : nullptr);
                    }
                    central.ReleaseListToSpans(objects.front(), kSize);
                }
                barrier.Wait();
            }
        });
    }

    for (auto& thread : threads) {
        thread.join();
    }
    CHECK(!failed.load());
    CHECK(cross_span_release_seen.load());
    CHECK(ActiveSpanCount() == baseline);
}

}  // namespace

int main() {
    TestSpanSlicing(24);
    TestSpanSlicing(9216);
    TestSpanSlicing(64);
    TestSmallSizePreservesLock(0);
    TestSmallSizePreservesLock(4);
    for (const std::size_t size : {8, 24, 128, 9216}) {
        TestRangeRoundTrip(size);
    }
    TestPartialRange();
    TestInvalidInputs();
    TestConcurrentFetchAndRelease();
    return g_failures == 0 ? 0 : 1;
}
