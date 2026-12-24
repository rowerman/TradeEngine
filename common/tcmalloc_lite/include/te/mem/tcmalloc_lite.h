#pragma once

#include <cstddef>

namespace te::mem {

struct AllocatorStats {
    std::size_t os_allocated_bytes{0};
    std::size_t os_freed_bytes{0};
    std::size_t large_alloc_count{0};
    std::size_t active_spans{0};
    std::size_t free_pages{0};
};

const char* Version() noexcept;
[[nodiscard]] void* Allocate(std::size_t size) noexcept;
[[nodiscard]] void* AllocateAligned(
    std::size_t size,
    std::size_t alignment) noexcept;
void Deallocate(void* ptr) noexcept;
void Deallocate(void* ptr, std::size_t size) noexcept;
void DeallocateAligned(
    void* ptr,
    std::size_t size,
    std::size_t alignment) noexcept;
AllocatorStats GetStats() noexcept;

}  // namespace te::mem
