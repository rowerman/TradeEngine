#include "internal/system_alloc.h"

#include <cstddef>
#include <cstdio>
#include <cstdint>
#include <limits>

#include <sys/mman.h>

#if defined(__SANITIZE_ADDRESS__)
#define TE_TCMALLOC_LITE_ADDRESS_SANITIZER 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define TE_TCMALLOC_LITE_ADDRESS_SANITIZER 1
#endif
#endif

#if defined(TE_TCMALLOC_LITE_ADDRESS_SANITIZER)
#include <sanitizer/asan_interface.h>
#endif

namespace {

using te::mem::internal::GetOsAllocatedBytes;
using te::mem::internal::GetOsFreedBytes;
using te::mem::internal::kPageSize;
using te::mem::internal::SystemAlloc;
using te::mem::internal::SystemAllocAligned;
using te::mem::internal::SystemFree;
using te::mem::internal::SystemFreeBytes;

int g_failures = 0;

#define CHECK(condition)                                                       \
    do {                                                                       \
        if (!(condition)) {                                                    \
            const char* const file = __FILE__;                                 \
            const int line = __LINE__;                                         \
            FailingCheck(file, line, #condition);                              \
        }                                                                      \
    } while (false)

void FailingCheck(const char* file, int line, const char* expression) {
    std::fprintf(
        stderr,
        "%s:%d: CHECK failed: %s\n",
        file,
        line,
        expression);
    ++g_failures;
}

void CheckPattern(void* ptr, std::size_t size, std::uint8_t seed) {
    auto* const bytes = static_cast<std::uint8_t*>(ptr);
    for (std::size_t i = 0; i < size; ++i) {
        bytes[i] = static_cast<std::uint8_t>(seed + i);
    }
    for (std::size_t i = 0; i < size; ++i) {
        CHECK(bytes[i] == static_cast<std::uint8_t>(seed + i));
    }
}

void TestSystemAllocAndFree() {
    const std::size_t page_counts[] = {1, 4, 128};
    for (const std::size_t kpages : page_counts) {
        const std::size_t size = kpages * kPageSize;
        const std::size_t allocated_before = GetOsAllocatedBytes();
        const std::size_t freed_before = GetOsFreedBytes();

        void* const ptr = SystemAlloc(kpages);
        CHECK(ptr != nullptr);
        if (ptr == nullptr) {
            continue;
        }
        CHECK(reinterpret_cast<std::uintptr_t>(ptr) % kPageSize == 0);
        CHECK(GetOsAllocatedBytes() == allocated_before + size);
        CheckPattern(ptr, size, static_cast<std::uint8_t>(kpages));

        SystemFree(ptr, kpages);
        CHECK(GetOsFreedBytes() == freed_before + size);
    }
}

void TestOverAlignedAllocAndFree() {
    const std::size_t alignments[] = {16 * kPageSize, 64 * kPageSize};
    const std::size_t sizes[] = {1, 5000, 65536};
    for (const std::size_t alignment : alignments) {
        for (const std::size_t size : sizes) {
            const std::size_t allocated_before = GetOsAllocatedBytes();
            const std::size_t freed_before = GetOsFreedBytes();
            std::size_t mapped_bytes = 0;

            void* const ptr =
                SystemAllocAligned(size, alignment, &mapped_bytes);
            CHECK(ptr != nullptr);
            if (ptr == nullptr) {
                continue;
            }
            CHECK(reinterpret_cast<std::uintptr_t>(ptr) % alignment == 0);
            const std::size_t effective_size = size == 0 ? 1 : size;
            const std::size_t expected_mapped_bytes =
                (effective_size + (kPageSize - 1)) & ~(kPageSize - 1);
            CHECK(mapped_bytes == expected_mapped_bytes);
            CHECK(GetOsAllocatedBytes() ==
                  allocated_before + mapped_bytes);
            CheckPattern(ptr, size, static_cast<std::uint8_t>(size));

            SystemFreeBytes(ptr, mapped_bytes);
            CHECK(GetOsFreedBytes() == freed_before + mapped_bytes);
        }
    }
}

void TestNormalAllocationVariants() {
    std::size_t mapped_bytes = 0;
    void* ptr =
        SystemAllocAligned(0, 64 * kPageSize, &mapped_bytes);
    CHECK(ptr != nullptr);
    if (ptr != nullptr) {
        CHECK(reinterpret_cast<std::uintptr_t>(ptr) % (64 * kPageSize) == 0);
        CHECK(mapped_bytes == kPageSize);
        SystemFreeBytes(ptr, mapped_bytes);
    }

    mapped_bytes = 0;
    const std::size_t expected_mapped_bytes =
        (5000 + (kPageSize - 1)) & ~(kPageSize - 1);
    ptr = SystemAllocAligned(5000, 64, &mapped_bytes);
    CHECK(ptr != nullptr);
    if (ptr != nullptr) {
        CHECK(reinterpret_cast<std::uintptr_t>(ptr) % kPageSize == 0);
        CHECK(mapped_bytes == expected_mapped_bytes);
        CheckPattern(ptr, 5000, 5);
        SystemFreeBytes(ptr, mapped_bytes);
    }

    mapped_bytes = 0;
    ptr = SystemAllocAligned(5000, kPageSize, &mapped_bytes);
    CHECK(ptr != nullptr);
    if (ptr != nullptr) {
        CHECK(reinterpret_cast<std::uintptr_t>(ptr) % kPageSize == 0);
        CHECK(mapped_bytes == expected_mapped_bytes);
        CheckPattern(ptr, 5000, 6);
        SystemFreeBytes(ptr, mapped_bytes);
    }
}

void TestInvalidInputs() {
    const std::size_t allocated_before = GetOsAllocatedBytes();
    const std::size_t freed_before = GetOsFreedBytes();
    const std::size_t max_size = std::numeric_limits<std::size_t>::max();
    std::size_t mapped_bytes = 123;

    CHECK(SystemAlloc(0) == nullptr);
    CHECK(SystemAlloc(max_size / kPageSize + 1) == nullptr);
    CHECK(SystemAllocAligned(1, 0, &mapped_bytes) == nullptr);
    CHECK(mapped_bytes == 0);
    mapped_bytes = 123;
    CHECK(SystemAllocAligned(1, 3, &mapped_bytes) == nullptr);
    CHECK(mapped_bytes == 0);
    CHECK(SystemAllocAligned(
              max_size - (kPageSize - 2), kPageSize, &mapped_bytes) ==
          nullptr);
    CHECK(mapped_bytes == 0);

    const std::size_t largest_power_of_two =
        std::size_t{1} << (std::numeric_limits<std::size_t>::digits - 1);
    CHECK(SystemAllocAligned(
              largest_power_of_two + kPageSize,
              largest_power_of_two,
              &mapped_bytes) == nullptr);
    CHECK(mapped_bytes == 0);

    SystemFree(nullptr, 1);
    SystemFree(reinterpret_cast<void*>(1), 0);
    SystemFree(reinterpret_cast<void*>(1), max_size / kPageSize + 1);
    SystemFreeBytes(nullptr, kPageSize);
    SystemFreeBytes(reinterpret_cast<void*>(1), 0);
    SystemFreeBytes(reinterpret_cast<void*>(1), kPageSize - 1);
    CHECK(GetOsAllocatedBytes() == allocated_before);
    CHECK(GetOsFreedBytes() == freed_before);
}

void* FailMmap(std::size_t) noexcept {
    return MAP_FAILED;
}

class MmapHookGuard {
public:
    explicit MmapHookGuard(te::mem::internal::MmapFn hook) noexcept
        : previous_hook_(
              te::mem::internal::SetMmapHookForTesting(hook)) {}

    ~MmapHookGuard() noexcept {
        (void)te::mem::internal::SetMmapHookForTesting(previous_hook_);
    }

    MmapHookGuard(const MmapHookGuard&) = delete;
    MmapHookGuard& operator=(const MmapHookGuard&) = delete;

private:
    te::mem::internal::MmapFn previous_hook_;
};

void TestMmapFailurePropagation() {
    const std::size_t allocated_before = GetOsAllocatedBytes();
    const std::size_t freed_before = GetOsFreedBytes();
    std::size_t mapped_bytes = 123;
    const MmapHookGuard hook_guard(&FailMmap);

    CHECK(SystemAlloc(4) == nullptr);
    CHECK(SystemAllocAligned(5000, kPageSize, &mapped_bytes) == nullptr);
    CHECK(mapped_bytes == 0);
    mapped_bytes = 123;
    CHECK(SystemAllocAligned(5000, 16 * kPageSize, &mapped_bytes) ==
          nullptr);
    CHECK(mapped_bytes == 0);
    CHECK(GetOsAllocatedBytes() == allocated_before);
    CHECK(GetOsFreedBytes() == freed_before);
}

void TestAddressSanitizerUnpoison() {
#if defined(TE_TCMALLOC_LITE_ADDRESS_SANITIZER)
    std::size_t mapped_bytes = 0;
    void* const ptr =
        SystemAllocAligned(kPageSize, kPageSize, &mapped_bytes);
    CHECK(ptr != nullptr);
    if (ptr == nullptr) {
        return;
    }

    ASAN_POISON_MEMORY_REGION(ptr, kPageSize);
    SystemFreeBytes(ptr, mapped_bytes);

    void* const next =
        SystemAllocAligned(kPageSize, kPageSize, &mapped_bytes);
    CHECK(next != nullptr);
    if (next != nullptr) {
        CheckPattern(next, kPageSize, 17);
        SystemFreeBytes(next, mapped_bytes);
    }
#endif
}

void TestStatsReturnToBaseline() {
    CHECK(GetOsAllocatedBytes() == GetOsFreedBytes());
}

}  // namespace

int main() {
    TestSystemAllocAndFree();
    TestOverAlignedAllocAndFree();
    TestNormalAllocationVariants();
    TestInvalidInputs();
    TestMmapFailurePropagation();
    TestAddressSanitizerUnpoison();
    TestStatsReturnToBaseline();
    return g_failures == 0 ? 0 : 1;
}
