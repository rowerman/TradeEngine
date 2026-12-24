#ifndef TE_MEM_INTERNAL_OBJECT_POOL_H_
#define TE_MEM_INTERNAL_OBJECT_POOL_H_

#include "internal/system_alloc.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <new>
#include <utility>

#if defined(__SANITIZE_ADDRESS__)
#define TE_TCMALLOC_LITE_OBJECT_POOL_ADDRESS_SANITIZER 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define TE_TCMALLOC_LITE_OBJECT_POOL_ADDRESS_SANITIZER 1
#endif
#endif

#if defined(TE_TCMALLOC_LITE_OBJECT_POOL_ADDRESS_SANITIZER)
#include <sanitizer/asan_interface.h>
#endif

namespace te::mem::internal {

template <typename T, std::size_t BlockBytes = 128 * 1024>
class ObjectPool {
    struct BlockHeader {
        BlockHeader* next;
        std::size_t num_pages;
    };

    static constexpr std::size_t AlignUp(
        std::size_t value,
        std::size_t alignment) noexcept {
        return (value + alignment - 1) & ~(alignment - 1);
    }

public:
    static constexpr std::size_t kSlotAlign =
        alignof(T) > alignof(void*) ? alignof(T) : alignof(void*);
    static constexpr std::size_t kSlotSize =
        AlignUp(sizeof(T) > sizeof(void*) ? sizeof(T) : sizeof(void*),
                kSlotAlign);

private:
    static constexpr std::size_t kHeaderAlignedSize =
        AlignUp(sizeof(BlockHeader), kSlotAlign);
    static constexpr std::size_t kMinimumBlockBytes =
        kHeaderAlignedSize + kSlotSize;
    static_assert(
        BlockBytes <=
            std::numeric_limits<std::size_t>::max() - (kPageSize - 1),
        "ObjectPool block size overflows when page aligned");
    static_assert(
        kMinimumBlockBytes <=
            std::numeric_limits<std::size_t>::max() - (kPageSize - 1),
        "ObjectPool minimum block size overflows when page aligned");
    static constexpr std::size_t kBlockBytes =
        AlignUp(BlockBytes > kMinimumBlockBytes ? BlockBytes
                                                : kMinimumBlockBytes,
                kPageSize);
    static constexpr std::size_t kBlockPages = kBlockBytes / kPageSize;

    static_assert(kSlotAlign <= kPageSize,
                  "ObjectPool slot alignment must not exceed the page size");
    static_assert(kBlockBytes % kPageSize == 0,
                  "ObjectPool block size must be page aligned");
    static_assert(kBlockBytes > kHeaderAlignedSize,
                  "ObjectPool block must contain at least one slot");

    static void* NextObj(void* obj) noexcept {
#if defined(TE_TCMALLOC_LITE_OBJECT_POOL_ADDRESS_SANITIZER)
        ASAN_UNPOISON_MEMORY_REGION(obj, sizeof(void*));
#endif
        void* next = nullptr;
        std::memcpy(&next, obj, sizeof(next));
        return next;
    }

    static void SetNextObj(void* obj, void* next) noexcept {
#if defined(TE_TCMALLOC_LITE_OBJECT_POOL_ADDRESS_SANITIZER)
        ASAN_UNPOISON_MEMORY_REGION(obj, sizeof(void*));
#endif
        std::memcpy(obj, &next, sizeof(next));
    }

    bool AddBlock() noexcept {
        void* const raw = SystemAlloc(kBlockPages);
        if (raw == nullptr) {
            return false;
        }

        auto* const header =
            ::new (raw) BlockHeader{blocks_, kBlockPages};
        blocks_ = header;
        memory_ = static_cast<std::byte*>(raw) + kHeaderAlignedSize;
        remain_bytes_ = kBlockBytes - kHeaderAlignedSize;
        ++block_count_;
        return true;
    }

    void PushFreeSlot(void* slot) noexcept {
        SetNextObj(slot, free_list_);
        free_list_ = slot;
        ++freelist_size_;
#if defined(TE_TCMALLOC_LITE_OBJECT_POOL_ADDRESS_SANITIZER)
        ASAN_POISON_MEMORY_REGION(slot, kSlotSize);
#endif
    }

    void* PopFreeSlot() noexcept {
        void* const slot = free_list_;
        free_list_ = NextObj(slot);
        --freelist_size_;
#if defined(TE_TCMALLOC_LITE_OBJECT_POOL_ADDRESS_SANITIZER)
        ASAN_UNPOISON_MEMORY_REGION(slot, kSlotSize);
#endif
        return slot;
    }

public:
    ObjectPool() noexcept = default;
    ObjectPool(const ObjectPool&) = delete;
    ObjectPool& operator=(const ObjectPool&) = delete;
    ObjectPool(ObjectPool&&) = delete;
    ObjectPool& operator=(ObjectPool&&) = delete;

    ~ObjectPool() {
        BlockHeader* block = blocks_;
        while (block != nullptr) {
            BlockHeader* const next = block->next;
            const std::size_t num_pages = block->num_pages;
            SystemFree(block, num_pages);
            block = next;
        }
    }

    template <typename... Args>
    T* New(Args&&... args) {
        void* slot = nullptr;
        if (free_list_ != nullptr) {
            slot = PopFreeSlot();
        } else {
            if (remain_bytes_ < kSlotSize && !AddBlock()) {
                return nullptr;
            }
            slot = memory_;
            memory_ += kSlotSize;
            remain_bytes_ -= kSlotSize;
        }

        try {
            return ::new (slot) T(std::forward<Args>(args)...);
        } catch (...) {
            PushFreeSlot(slot);
            throw;
        }
    }

    void Delete(T* obj) noexcept {
        if (obj == nullptr) {
            return;
        }
        obj->~T();
        PushFreeSlot(obj);
    }

    std::size_t block_count() const noexcept {
        return block_count_;
    }

    std::size_t freelist_size() const noexcept {
        return freelist_size_;
    }

private:
    BlockHeader* blocks_ = nullptr;
    void* free_list_ = nullptr;
    std::byte* memory_ = nullptr;
    std::size_t remain_bytes_ = 0;
    std::size_t block_count_ = 0;
    std::size_t freelist_size_ = 0;
};

}  // namespace te::mem::internal

#if defined(TE_TCMALLOC_LITE_OBJECT_POOL_ADDRESS_SANITIZER)
#undef TE_TCMALLOC_LITE_OBJECT_POOL_ADDRESS_SANITIZER
#endif

#endif  // TE_MEM_INTERNAL_OBJECT_POOL_H_
