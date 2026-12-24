#ifndef TE_MEM_INTERNAL_SYSTEM_ALLOC_H_
#define TE_MEM_INTERNAL_SYSTEM_ALLOC_H_

#include <cstddef>

namespace te::mem::internal {

inline constexpr std::size_t kPageShift = 12;
inline constexpr std::size_t kPageSize = std::size_t{1} << kPageShift;

// A failed mapping must return MAP_FAILED rather than nullptr.
using MmapFn = void* (*)(std::size_t bytes) noexcept;

void* SystemAlloc(std::size_t kpages) noexcept;

void* SystemAllocAligned(
    std::size_t size,
    std::size_t alignment,
    std::size_t* out_mapped_bytes = nullptr) noexcept;

void SystemFree(void* ptr, std::size_t kpages) noexcept;
void SystemFreeBytes(void* ptr, std::size_t bytes) noexcept;

MmapFn SetMmapHookForTesting(MmapFn hook) noexcept;

std::size_t GetOsAllocatedBytes() noexcept;
std::size_t GetOsFreedBytes() noexcept;

}  // namespace te::mem::internal

#endif  // TE_MEM_INTERNAL_SYSTEM_ALLOC_H_
