#include "te/mem/tcmalloc_lite.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <thread>
#include <vector>

namespace {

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

static_assert(noexcept(te::mem::Allocate(1)));
static_assert(noexcept(te::mem::AllocateAligned(1, 1)));
static_assert(noexcept(te::mem::Deallocate(nullptr)));
static_assert(noexcept(te::mem::Deallocate(nullptr, 1)));
static_assert(noexcept(te::mem::DeallocateAligned(nullptr, 1, 1)));
static_assert(noexcept(te::mem::GetStats()));

void WriteAndVerify(void* ptr, std::size_t size) {
    CHECK(ptr != nullptr);
    if (ptr == nullptr) {
        return;
    }

    const std::size_t effective = size == 0 ? 1 : size;
    auto* const bytes = static_cast<unsigned char*>(ptr);
    bytes[0] = 0x5A;
    CHECK(bytes[0] == 0x5A);
    if (effective > 1) {
        bytes[effective - 1] = 0xA5;
        CHECK(bytes[effective - 1] == 0xA5);
    }
}

void CheckAlignedAllocation(
    std::size_t size,
    std::size_t alignment) {
    void* const first = te::mem::AllocateAligned(size, alignment);
    void* const second = te::mem::AllocateAligned(size, alignment);
    CHECK(first != nullptr);
    CHECK(second != nullptr);
    CHECK(
        first == nullptr ||
        reinterpret_cast<std::uintptr_t>(first) % alignment == 0);
    CHECK(
        second == nullptr ||
        reinterpret_cast<std::uintptr_t>(second) % alignment == 0);
    WriteAndVerify(first, size);
    WriteAndVerify(second, size);
    te::mem::Deallocate(first);
    te::mem::DeallocateAligned(second, size, alignment);
}

void TestZeroSize() {
    void* const first = te::mem::Allocate(0);
    void* const second = te::mem::Allocate(0);
    CHECK(first != nullptr);
    CHECK(second != nullptr);
    CHECK(
        first == nullptr ||
        reinterpret_cast<std::uintptr_t>(first) % 8 == 0);
    CHECK(
        second == nullptr ||
        reinterpret_cast<std::uintptr_t>(second) % 8 == 0);
    WriteAndVerify(first, 0);
    WriteAndVerify(second, 0);
    te::mem::Deallocate(first);
    te::mem::Deallocate(second, 0);
}

void TestTierSizes() {
    const std::array<std::size_t, 10> tier_one{
        1,
        7,
        8,
        16,
        24,
        128,
        1024,
        9216,
        65536,
        262144};
    for (const std::size_t size : tier_one) {
        void* const first = te::mem::Allocate(size);
        void* const second = te::mem::Allocate(size);
        CHECK(first != nullptr);
        CHECK(second != nullptr);
        WriteAndVerify(first, size);
        WriteAndVerify(second, size);
        te::mem::Deallocate(first);
        te::mem::Deallocate(second, size);
    }

    const std::array<std::size_t, 3> tier_two{
        262145,
        300000,
        524288};
    for (const std::size_t size : tier_two) {
        void* const first = te::mem::Allocate(size);
        void* const second = te::mem::Allocate(size);
        CHECK(first != nullptr);
        CHECK(second != nullptr);
        WriteAndVerify(first, size);
        WriteAndVerify(second, size);
        te::mem::Deallocate(first);
        te::mem::Deallocate(second, size);
    }

    const std::array<std::size_t, 3> tier_three{
        524289,
        1024 * 1024,
        16 * 1024 * 1024};
    for (const std::size_t size : tier_three) {
        void* const first = te::mem::Allocate(size);
        void* const second = te::mem::Allocate(size);
        CHECK(first != nullptr);
        CHECK(second != nullptr);
        WriteAndVerify(first, size);
        WriteAndVerify(second, size);
        te::mem::Deallocate(first);
        te::mem::Deallocate(second, size);
    }
}

void TestNullAndInvalidAlignedRequests() {
    te::mem::Deallocate(nullptr);
    te::mem::Deallocate(nullptr, 64);
    te::mem::DeallocateAligned(nullptr, 64, 64);

    const std::array<std::size_t, 4> invalid_alignments{0, 3, 6, 12};
    for (const std::size_t alignment : invalid_alignments) {
        CHECK(te::mem::AllocateAligned(64, alignment) == nullptr);
    }
    CHECK(
        te::mem::AllocateAligned(
            std::numeric_limits<std::size_t>::max(),
            64) == nullptr);
}

void TestValidAlignedAllocations() {
    const std::array<std::size_t, 5> alignments{
        16,
        64,
        4096,
        16 * 1024,
        64 * 1024};
    const std::array<std::size_t, 3> sizes{0, 1, 5000};
    for (const std::size_t alignment : alignments) {
        for (const std::size_t size : sizes) {
            CheckAlignedAllocation(size, alignment);
        }
    }
}

void TestCrossThreadDeallocation() {
    struct Blocks {
        void* tier_one{nullptr};
        void* tier_two{nullptr};
        void* tier_three{nullptr};
        void* aligned{nullptr};
    } blocks;

    std::thread producer([&blocks] {
        blocks.tier_one = te::mem::Allocate(1024);
        blocks.tier_two = te::mem::Allocate(300000);
        blocks.tier_three = te::mem::Allocate(1024 * 1024);
        blocks.aligned = te::mem::AllocateAligned(5000, 64 * 1024);
        WriteAndVerify(blocks.tier_one, 1024);
        WriteAndVerify(blocks.tier_two, 300000);
        WriteAndVerify(blocks.tier_three, 1024 * 1024);
        WriteAndVerify(blocks.aligned, 5000);
    });
    producer.join();

    CHECK(blocks.tier_one != nullptr);
    CHECK(blocks.tier_two != nullptr);
    CHECK(blocks.tier_three != nullptr);
    CHECK(blocks.aligned != nullptr);

    std::thread consumer([&blocks] {
        te::mem::Deallocate(blocks.tier_one);
        te::mem::Deallocate(blocks.tier_two);
        te::mem::Deallocate(blocks.tier_three);
        te::mem::Deallocate(blocks.aligned);
    });
    consumer.join();
}

void TestStats() {
    const te::mem::AllocatorStats baseline = te::mem::GetStats();
    CHECK(baseline.os_allocated_bytes > 0);

    void* const tier_two = te::mem::Allocate(300000);
    void* const tier_three = te::mem::Allocate(1024 * 1024);
    void* const aligned =
        te::mem::AllocateAligned(5000, 64 * 1024);
    CHECK(tier_two != nullptr);
    CHECK(tier_three != nullptr);
    CHECK(aligned != nullptr);

    const te::mem::AllocatorStats live = te::mem::GetStats();
    CHECK(live.large_alloc_count == baseline.large_alloc_count + 3);
    CHECK(live.active_spans == baseline.active_spans + 3);
    CHECK(live.os_allocated_bytes > 0);
    CHECK(live.os_freed_bytes > 0);

    te::mem::Deallocate(tier_two);
    te::mem::Deallocate(tier_three, 1024 * 1024);
    te::mem::DeallocateAligned(aligned, 5000, 64 * 1024);

    const te::mem::AllocatorStats after = te::mem::GetStats();
    CHECK(after.large_alloc_count == live.large_alloc_count);
    CHECK(after.active_spans == baseline.active_spans);
}

void TestMultiThreadedSizelessDeallocate() {
    constexpr std::size_t kThreads = 4;
    constexpr std::size_t kIters = 200;
    constexpr std::size_t kSizes[] = {16, 64, 256, 1024, 4096, 300000};

    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (std::size_t t = 0; t < kThreads; ++t) {
        threads.emplace_back([t, &kSizes] {
            std::vector<void*> ptrs;
            ptrs.reserve(kIters);
            for (std::size_t i = 0; i < kIters; ++i) {
                const std::size_t sz = kSizes[(t + i) % 6];
                void* p = te::mem::Allocate(sz);
                CHECK(p != nullptr);
                if (p != nullptr) {
                    WriteAndVerify(p, sz < 128 ? sz : 128);
                    ptrs.push_back(p);
                }
                if (ptrs.size() >= 16) {
                    te::mem::Deallocate(ptrs.front());
                    ptrs.erase(ptrs.begin());
                }
            }
            for (void* p : ptrs) {
                te::mem::Deallocate(p);
            }
        });
    }
    for (auto& th : threads) {
        th.join();
    }
}

void TestMultiThreadedAlignedStress() {
    constexpr std::size_t kThreads = 4;
    constexpr std::size_t kIters = 64;
    constexpr std::size_t kAlignments[] = {64, 4096, 64 * 1024};

    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (std::size_t t = 0; t < kThreads; ++t) {
        threads.emplace_back([t, &kAlignments] {
            for (std::size_t i = 0; i < kIters; ++i) {
                const std::size_t align = kAlignments[(t + i) % 3];
                const std::size_t sz = 128 + ((i * 73) % 8192);
                void* p = te::mem::AllocateAligned(sz, align);
                CHECK(p != nullptr);
                if (p != nullptr) {
                    CHECK(reinterpret_cast<std::uintptr_t>(p) % align == 0);
                    WriteAndVerify(p, sz < 128 ? sz : 128);
                    te::mem::DeallocateAligned(p, sz, align);
                }
            }
        });
    }
    for (auto& th : threads) {
        th.join();
    }
}

}  // namespace

int main() {
    TestZeroSize();
    TestTierSizes();
    TestNullAndInvalidAlignedRequests();
    TestValidAlignedAllocations();
    TestCrossThreadDeallocation();
    TestMultiThreadedSizelessDeallocate();
    TestMultiThreadedAlignedStress();
    TestStats();
    return g_failures == 0 ? 0 : 1;
}
