#include "internal/system_alloc.h"

#include <atomic>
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

namespace te::mem::internal {
namespace {

using AtomicSize = std::atomic<std::size_t>;

AtomicSize g_os_allocated_bytes{0};
AtomicSize g_os_freed_bytes{0};
std::atomic<MmapFn> g_mmap_hook{nullptr};

void* MapPages(std::size_t bytes) noexcept {
    const MmapFn hook = g_mmap_hook.load(std::memory_order_relaxed);
    if (hook != nullptr) {
        return hook(bytes);
    }
    return mmap(
        nullptr,
        bytes,
        PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANONYMOUS,
        -1,
        0);
}

}  // namespace

void* SystemAlloc(std::size_t kpages) noexcept {
    if (kpages == 0 ||
        kpages > std::numeric_limits<std::size_t>::max() / kPageSize) {
        return nullptr;
    }

    const std::size_t bytes = kpages * kPageSize;
    void* const ptr = MapPages(bytes);
    if (ptr == MAP_FAILED) {
        return nullptr;
    }

    g_os_allocated_bytes.fetch_add(bytes, std::memory_order_relaxed);
    return ptr;
}

void* SystemAllocAligned(
    std::size_t size,
    std::size_t alignment,
    std::size_t* out_mapped_bytes) noexcept {
    if (out_mapped_bytes != nullptr) {
        *out_mapped_bytes = 0;
    }
    if (alignment == 0 || (alignment & (alignment - 1)) != 0) {
        return nullptr;
    }

    const std::size_t effective_size = size == 0 ? 1 : size;
    const std::size_t max_size = std::numeric_limits<std::size_t>::max();
    if (effective_size > max_size - (kPageSize - 1)) {
        return nullptr;
    }

    const std::size_t mapped_bytes =
        (effective_size + (kPageSize - 1)) & ~(kPageSize - 1);
    const std::size_t effective_alignment =
        alignment < kPageSize ? kPageSize : alignment;

    if (effective_alignment == kPageSize) {
        void* const ptr = SystemAlloc(mapped_bytes / kPageSize);
        if (ptr != nullptr && out_mapped_bytes != nullptr) {
            *out_mapped_bytes = mapped_bytes;
        }
        return ptr;
    }

    const std::size_t overage = effective_alignment - kPageSize;
    if (mapped_bytes > max_size - overage) {
        return nullptr;
    }
    const std::size_t total_bytes = mapped_bytes + overage;
    void* const mapping = MapPages(total_bytes);
    if (mapping == MAP_FAILED) {
        return nullptr;
    }

    const auto base = reinterpret_cast<std::uintptr_t>(mapping);
    if (base >
        std::numeric_limits<std::uintptr_t>::max() -
            (effective_alignment - 1)) {
        (void)munmap(mapping, total_bytes);
        return nullptr;
    }

    const auto aligned_address =
        (base + (static_cast<std::uintptr_t>(effective_alignment - 1))) &
        ~(effective_alignment - 1);
    const std::uintptr_t prefix = aligned_address - base;
    if (prefix > overage) {
        (void)munmap(mapping, total_bytes);
        return nullptr;
    }

    const std::size_t trailing =
        total_bytes - static_cast<std::size_t>(prefix) - mapped_bytes;
    if (trailing != 0 &&
        munmap(
            reinterpret_cast<void*>(aligned_address + mapped_bytes),
            trailing) != 0) {
        (void)munmap(mapping, total_bytes);
        return nullptr;
    }
    if (prefix != 0 && munmap(mapping, prefix) != 0) {
        (void)munmap(mapping, prefix + mapped_bytes);
        return nullptr;
    }

    g_os_allocated_bytes.fetch_add(mapped_bytes, std::memory_order_relaxed);
    if (out_mapped_bytes != nullptr) {
        *out_mapped_bytes = mapped_bytes;
    }
    return reinterpret_cast<void*>(aligned_address);
}

void SystemFreeBytes(void* ptr, std::size_t bytes) noexcept {
    if (ptr == nullptr || bytes == 0 || bytes % kPageSize != 0) {
        return;
    }

#if defined(TE_TCMALLOC_LITE_ADDRESS_SANITIZER)
    ASAN_UNPOISON_MEMORY_REGION(ptr, bytes);
#endif

    if (munmap(ptr, bytes) != 0) {
        return;
    }
    g_os_freed_bytes.fetch_add(bytes, std::memory_order_relaxed);
}

void SystemFree(void* ptr, std::size_t kpages) noexcept {
    if (kpages == 0 ||
        kpages > std::numeric_limits<std::size_t>::max() / kPageSize) {
        return;
    }
    SystemFreeBytes(ptr, kpages * kPageSize);
}

MmapFn SetMmapHookForTesting(MmapFn hook) noexcept {
    return g_mmap_hook.exchange(hook, std::memory_order_relaxed);
}

std::size_t GetOsAllocatedBytes() noexcept {
    return g_os_allocated_bytes.load(std::memory_order_relaxed);
}

std::size_t GetOsFreedBytes() noexcept {
    return g_os_freed_bytes.load(std::memory_order_relaxed);
}

}  // namespace te::mem::internal
