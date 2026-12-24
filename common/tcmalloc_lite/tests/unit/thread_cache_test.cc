#include "internal/page_cache.h"
#include "internal/thread_cache.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <random>
#include <thread>
#include <vector>

namespace {

using te::mem::internal::GetThreadCache;
using te::mem::internal::IsThreadCacheDestroyed;
using te::mem::internal::kMaxBytes;
using te::mem::internal::PageCache;
using te::mem::internal::SizeClass;
using te::mem::internal::ThreadCache;
using te::mem::internal::ThreadCacheAllocate;
using te::mem::internal::ThreadCacheDeallocate;

std::atomic<int> g_failures{0};

void FailingCheck(const char* file, int line, const char* expression) {
    std::fprintf(stderr, "%s:%d: CHECK failed: %s\n",
                 file, line, expression);
    g_failures.fetch_add(1, std::memory_order_relaxed);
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

std::byte PatternByte(std::size_t index, std::size_t seed) {
    return static_cast<std::byte>(
        (index * 131U + seed * 17U) & 0xFFU);
}

bool FillAndVerify(void* ptr, std::size_t requested_size,
                   std::size_t seed) {
    const std::size_t size = requested_size == 0 ? 1 : requested_size;
    auto* const bytes = static_cast<std::byte*>(ptr);
    for (std::size_t i = 0; i < size; ++i) {
        bytes[i] = PatternByte(i, seed);
    }
    for (std::size_t i = 0; i < size; ++i) {
        if (bytes[i] != PatternByte(i, seed)) {
            return false;
        }
    }
    return true;
}

struct StressObject {
    void* ptr;
    std::size_t size;
    std::size_t seed;
};

void WriteStressPattern(void* ptr, std::size_t size, std::size_t seed) {
    auto* const bytes = static_cast<std::byte*>(ptr);
    const std::size_t count = std::min<std::size_t>(size, 16);
    for (std::size_t i = 0; i < count; ++i) {
        bytes[i] = PatternByte(i, seed);
    }
    if (size >= 2 * count) {
        for (std::size_t i = 0; i < count; ++i) {
            bytes[size - count + i] = PatternByte(i, seed + 1);
        }
    }
}

bool VerifyStressPattern(const StressObject& object) {
    const auto* const bytes = static_cast<const std::byte*>(object.ptr);
    const std::size_t count =
        std::min<std::size_t>(object.size, 16);
    for (std::size_t i = 0; i < count; ++i) {
        if (bytes[i] != PatternByte(i, object.seed)) {
            return false;
        }
    }
    if (object.size >= 2 * count) {
        for (std::size_t i = 0; i < count; ++i) {
            if (bytes[object.size - count + i] !=
                PatternByte(i, object.seed + 1)) {
                return false;
            }
        }
    }
    return true;
}

void TestSingleThreadSizes() {
    const std::size_t baseline = ActiveSpanCount();
    std::thread worker([baseline] {
        constexpr std::array<std::size_t, 9> kSizes{{
            0, 1, 8, 24, 128, 1024, 9216, 65536, 262144,
        }};

        for (std::size_t i = 0; i < kSizes.size(); ++i) {
            const std::size_t size = kSizes[i];
            void* const ptr = ThreadCacheAllocate(size);
            CHECK(ptr != nullptr);
            if (ptr == nullptr) {
                continue;
            }
            CHECK(FillAndVerify(ptr, size, i + 1));
            ThreadCacheDeallocate(ptr, size);
        }
        CHECK(!IsThreadCacheDestroyed());
        CHECK(ActiveSpanCount() >= baseline);
    });
    worker.join();
    CHECK(ActiveSpanCount() == baseline);
}

void TestSlowStartBatchGrowth() {
    const std::size_t baseline = ActiveSpanCount();
    std::thread worker([baseline] {
        ThreadCache* const cache = GetThreadCache();
        CHECK(cache != nullptr);
        if (cache == nullptr) {
            return;
        }

        constexpr std::size_t kSize = 64;
        const std::size_t initial_max = cache->FreeListMaxSize(kSize);
        std::vector<void*> objects;
        objects.reserve(20000);
        for (std::size_t i = 0; i < 20000; ++i) {
            void* const ptr = cache->Allocate(kSize);
            CHECK(ptr != nullptr);
            if (ptr == nullptr) {
                break;
            }
            objects.push_back(ptr);
        }

        const std::size_t grown_max = cache->FreeListMaxSize(kSize);
        CHECK(initial_max == 1);
        CHECK(grown_max > initial_max);
        CHECK(grown_max <= SizeClass::NumMoveSize(kSize));

        for (void* const ptr : objects) {
            cache->Deallocate(ptr, kSize);
        }
        CHECK(ActiveSpanCount() >= baseline);
    });
    worker.join();
    CHECK(ActiveSpanCount() == baseline);
}

void TestConsumerSideBatchReclaim() {
    const std::size_t baseline = ActiveSpanCount();
    std::vector<void*> objects;
    objects.reserve(4096);

    std::thread producer([&objects] {
        for (std::size_t i = 0; i < 4096; ++i) {
            void* const ptr = ThreadCacheAllocate(64);
            CHECK(ptr != nullptr);
            if (ptr != nullptr) {
                static_cast<std::byte*>(ptr)[0] =
                    PatternByte(0, i);
                objects.push_back(ptr);
            }
        }
    });
    producer.join();

    std::size_t consumer_max = 0;
    std::thread consumer([&objects, &consumer_max] {
        for (void* const ptr : objects) {
            ThreadCacheDeallocate(ptr, 64);
        }
        ThreadCache* const cache = GetThreadCache();
        CHECK(cache != nullptr);
        if (cache != nullptr) {
            consumer_max = cache->FreeListMaxSize(64);
        }
    });
    consumer.join();

    CHECK(consumer_max > 1);
    CHECK(consumer_max <= SizeClass::NumMoveSize(64));
    CHECK(ActiveSpanCount() == baseline);
}

std::atomic<int> g_exit_objects_destroyed{0};
std::atomic<int> g_exit_object_failures{0};

class ExitOperation {
public:
    explicit ExitOperation(bool expected_destroyed) noexcept
        : expected_destroyed_(expected_destroyed) {}

    ~ExitOperation() noexcept {
        if (IsThreadCacheDestroyed() != expected_destroyed_) {
            g_exit_object_failures.fetch_add(
                1, std::memory_order_relaxed);
        }

        void* const ptr = ThreadCacheAllocate(64);
        if (ptr == nullptr ||
            !FillAndVerify(ptr, 64, 29)) {
            g_exit_object_failures.fetch_add(
                1, std::memory_order_relaxed);
        }
        ThreadCacheDeallocate(ptr, 64);
        g_exit_objects_destroyed.fetch_add(
            1, std::memory_order_relaxed);
    }

private:
    bool expected_destroyed_;
};

void ConstructBeforeGuard() {
    thread_local ExitOperation operation(true);
    (void)operation;
}

void ConstructAfterGuard() {
    thread_local ExitOperation operation(false);
    (void)operation;
}

void TestTlsDestructionOrderSafety() {
    const std::size_t baseline = ActiveSpanCount();
    g_exit_objects_destroyed.store(0);
    g_exit_object_failures.store(0);

    std::thread worker {
        [] {
            ConstructBeforeGuard();

            void* const ptr = ThreadCacheAllocate(64);
            CHECK(ptr != nullptr);
            if (ptr != nullptr) {
                CHECK(FillAndVerify(ptr, 64, 7));
                ThreadCacheDeallocate(ptr, 64);
            }

            ConstructAfterGuard();
        }
    };
    worker.join();

    CHECK(g_exit_objects_destroyed.load() == 2);
    CHECK(g_exit_object_failures.load() == 0);
    CHECK(ActiveSpanCount() == baseline);
}

void TestMultiThreadedStress() {
    const std::size_t baseline = ActiveSpanCount();
    constexpr std::size_t kThreadCount = 4;
    std::array<std::thread, kThreadCount> workers;

    for (std::size_t thread_index = 0;
         thread_index < workers.size(); ++thread_index) {
        workers[thread_index] = std::thread([thread_index] {
            std::mt19937_64 random(0x5A17ULL + thread_index);
            std::uniform_int_distribution<std::size_t> size_distribution(
                1, kMaxBytes);
            std::uniform_int_distribution<std::size_t> slot_distribution(
                0, 15);
            std::vector<StressObject> objects;
            objects.reserve(16);

            for (std::size_t iteration = 0;
                 iteration < 10000; ++iteration) {
                if (objects.size() == objects.capacity()) {
                    const std::size_t slot =
                        slot_distribution(random);
                    CHECK(VerifyStressPattern(objects[slot]));
                    ThreadCacheDeallocate(
                        objects[slot].ptr, objects[slot].size);
                    objects[slot] = objects.back();
                    objects.pop_back();
                }

                const std::size_t size = size_distribution(random);
                void* const ptr = ThreadCacheAllocate(size);
                CHECK(ptr != nullptr);
                if (ptr == nullptr) {
                    continue;
                }
                const auto address =
                    reinterpret_cast<std::uintptr_t>(ptr);
                const std::size_t rounded_size =
                    SizeClass::RoundUp(size);
                for (const StressObject& object : objects) {
                    const auto existing_address =
                        reinterpret_cast<std::uintptr_t>(object.ptr);
                    const std::size_t existing_size =
                        SizeClass::RoundUp(object.size);
                    CHECK(address + rounded_size <= existing_address ||
                          existing_address + existing_size <= address);
                }
                const std::size_t seed =
                    thread_index * 100000U + iteration;
                WriteStressPattern(ptr, size, seed);
                objects.push_back({ptr, size, seed});
            }

            for (const StressObject& object : objects) {
                CHECK(VerifyStressPattern(object));
                ThreadCacheDeallocate(object.ptr, object.size);
            }
        });
    }

    for (std::thread& worker : workers) {
        worker.join();
    }
    CHECK(ActiveSpanCount() == baseline);
}

}  // namespace

int main() {
    TestSingleThreadSizes();
    TestSlowStartBatchGrowth();
    TestConsumerSideBatchReclaim();
    TestTlsDestructionOrderSafety();
    TestMultiThreadedStress();
    return g_failures.load() == 0 ? 0 : 1;
}
