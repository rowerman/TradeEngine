#ifndef TE_MEM_INTERNAL_COMMON_H_
#define TE_MEM_INTERNAL_COMMON_H_

#include "internal/system_alloc.h"

#include <cassert>
#include <cstddef>

namespace te::mem::internal {

inline constexpr std::size_t kMaxBytes = 256 * 1024;
inline constexpr std::size_t kNumFreeLists = 208;
inline constexpr std::size_t kNumPages = 129;

class SizeClass {
public:
    static constexpr std::size_t RoundUp(std::size_t size) noexcept {
        size = Normalize(size);
        assert(size <= kMaxBytes);
        if (size > kMaxBytes) {
            return kMaxBytes;
        }

        std::size_t alignment = 8;
        if (size > 64 * 1024) {
            alignment = 8 * 1024;
        } else if (size > 8 * 1024) {
            alignment = 1024;
        } else if (size > 1024) {
            alignment = 128;
        } else if (size > 128) {
            alignment = 16;
        }
        return (size + alignment - 1) & ~(alignment - 1);
    }

    static constexpr std::size_t Index(std::size_t size) noexcept {
        size = Normalize(size);
        assert(size <= kMaxBytes);
        if (size > kMaxBytes) {
            return kNumFreeLists - 1;
        }

        const std::size_t rounded = RoundUp(size);
        if (rounded <= 128) {
            return rounded / 8 - 1;
        }
        if (rounded <= 1024) {
            return 15 + (rounded - 128) / 16;
        }
        if (rounded <= 8 * 1024) {
            return 71 + (rounded - 1024) / 128;
        }
        if (rounded <= 64 * 1024) {
            return 127 + (rounded - 8 * 1024) / 1024;
        }
        return 183 + (rounded - 64 * 1024) / (8 * 1024);
    }

    static constexpr std::size_t NumMoveSize(std::size_t size) noexcept {
        size = Normalize(size);
        const std::size_t count = kMaxBytes / size;
        return count < 2 ? 2 : count > 512 ? 512 : count;
    }

    static constexpr std::size_t NumMovePage(std::size_t size) noexcept {
        size = Normalize(size);
        const std::size_t count = NumMoveSize(size);
        const std::size_t pages =
            ((size >> kPageShift) * count) +
            (((size & (kPageSize - 1)) * count) >> kPageShift);
        return pages == 0 ? 1 : pages;
    }

private:
    static constexpr std::size_t Normalize(std::size_t size) noexcept {
        return size == 0 ? 1 : size;
    }
};

}  // namespace te::mem::internal

#endif  // TE_MEM_INTERNAL_COMMON_H_
