#ifndef TE_MEM_INTERNAL_COMMON_H_
#define TE_MEM_INTERNAL_COMMON_H_

#include "internal/system_alloc.h"

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>

#if defined(__SANITIZE_ADDRESS__)
#define TE_TCMALLOC_LITE_COMMON_ADDRESS_SANITIZER 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define TE_TCMALLOC_LITE_COMMON_ADDRESS_SANITIZER 1
#endif
#endif

#if defined(TE_TCMALLOC_LITE_COMMON_ADDRESS_SANITIZER)
#include <sanitizer/asan_interface.h>
#endif

namespace te::mem::internal {

inline constexpr std::size_t kMaxBytes = 256 * 1024;
inline constexpr std::size_t kNumFreeLists = 208;
inline constexpr std::size_t kNumPages = 129;

using PageId = std::uintptr_t;

struct Span {
    PageId page_id{0};
    std::size_t num_pages{0};
    Span* next{nullptr};
    Span* prev{nullptr};
    std::size_t obj_size{0};
    std::size_t use_count{0};
    void* free_list{nullptr};
    bool is_used{false};
    bool is_large{false};
};

class SpanList {
public:
    SpanList() noexcept {
        head_.next = &head_;
        head_.prev = &head_;
    }

    SpanList(const SpanList&) = delete;
    SpanList& operator=(const SpanList&) = delete;
    SpanList(SpanList&&) = delete;
    SpanList& operator=(SpanList&&) = delete;

    Span* Begin() noexcept {
        return head_.next;
    }

    const Span* Begin() const noexcept {
        return head_.next;
    }

    Span* End() noexcept {
        return &head_;
    }

    const Span* End() const noexcept {
        return &head_;
    }

    bool Empty() const noexcept {
        return head_.next == &head_;
    }

    void PushFront(Span* span) noexcept {
        Insert(Begin(), span);
    }

    Span* PopFront() noexcept {
        if (Empty()) {
            return nullptr;
        }

        Span* const span = head_.next;
        Erase(span);
        return span;
    }

    void Insert(Span* pos, Span* new_span) noexcept {
        assert(pos != nullptr);
        assert(new_span != nullptr);
        if (pos == nullptr || new_span == nullptr) {
            return;
        }

        new_span->next = pos;
        new_span->prev = pos->prev;
        pos->prev->next = new_span;
        pos->prev = new_span;
    }

    void Erase(Span* pos) noexcept {
        assert(pos != nullptr);
        assert(pos != &head_);
        if (pos == nullptr || pos == &head_) {
            return;
        }

        pos->prev->next = pos->next;
        pos->next->prev = pos->prev;
        pos->next = nullptr;
        pos->prev = nullptr;
    }

    std::mutex& Mutex() noexcept {
        return mutex_;
    }

private:
    Span head_;
    std::mutex mutex_;
};

inline void* NextObj(void* obj) noexcept {
#if defined(TE_TCMALLOC_LITE_COMMON_ADDRESS_SANITIZER)
    ASAN_UNPOISON_MEMORY_REGION(obj, sizeof(void*));
#endif
    void* next = nullptr;
    std::memcpy(&next, obj, sizeof(next));
    return next;
}

inline void SetNextObj(void* obj, void* next) noexcept {
#if defined(TE_TCMALLOC_LITE_COMMON_ADDRESS_SANITIZER)
    ASAN_UNPOISON_MEMORY_REGION(obj, sizeof(void*));
#endif
    std::memcpy(obj, &next, sizeof(next));
}

class FreeList {
public:
    void Push(void* obj, std::size_t obj_size = 0) noexcept {
        if (obj == nullptr) {
            return;
        }
        SetNextObj(obj, free_list_);
        free_list_ = obj;
        ++size_;
#if defined(TE_TCMALLOC_LITE_COMMON_ADDRESS_SANITIZER)
        if (obj_size > 0) {
            ASAN_POISON_MEMORY_REGION(obj, obj_size);
        }
#else
        (void)obj_size;
#endif
    }

    void* Pop(std::size_t obj_size = 0) noexcept {
        if (free_list_ == nullptr) {
            return nullptr;
        }
        void* const obj = free_list_;
        free_list_ = NextObj(obj);
        --size_;
#if defined(TE_TCMALLOC_LITE_COMMON_ADDRESS_SANITIZER)
        if (obj_size > 0) {
            ASAN_UNPOISON_MEMORY_REGION(obj, obj_size);
        }
#else
        (void)obj_size;
#endif
        return obj;
    }

    void PushRange(void* start, void* end, std::size_t n,
                   std::size_t obj_size = 0) noexcept {
        assert(start != nullptr);
        assert(end != nullptr);
        assert(n > 0);
        if (start == nullptr || end == nullptr || n == 0) {
            return;
        }
        SetNextObj(end, free_list_);
#if defined(TE_TCMALLOC_LITE_COMMON_ADDRESS_SANITIZER)
        if (obj_size > 0) {
            void* current = start;
            for (std::size_t i = 0; i < n; ++i) {
                void* const next = NextObj(current);
                ASAN_POISON_MEMORY_REGION(current, obj_size);
                current = next;
            }
        }
#else
        (void)obj_size;
#endif
        free_list_ = start;
        size_ += n;
    }

    std::size_t PopRange(void*& start, void*& end, std::size_t n,
                         std::size_t obj_size = 0) noexcept {
        start = nullptr;
        end = nullptr;
        if (free_list_ == nullptr || n == 0) {
            return 0;
        }

        start = free_list_;
        end = start;
        std::size_t actual = 1;
        while (actual < n) {
            void* const next = NextObj(end);
#if defined(TE_TCMALLOC_LITE_COMMON_ADDRESS_SANITIZER)
            if (obj_size > 0) {
                ASAN_UNPOISON_MEMORY_REGION(end, obj_size);
            }
#endif
            if (next == nullptr) {
                break;
            }
            end = next;
            ++actual;
        }

        free_list_ = NextObj(end);
#if defined(TE_TCMALLOC_LITE_COMMON_ADDRESS_SANITIZER)
        if (obj_size > 0) {
            ASAN_UNPOISON_MEMORY_REGION(end, obj_size);
        }
#else
        (void)obj_size;
#endif
        size_ -= actual;
        SetNextObj(end, nullptr);
        return actual;
    }

    bool Empty() const noexcept {
        return free_list_ == nullptr;
    }

    std::size_t Size() const noexcept {
        return size_;
    }

    std::size_t& MaxSize() noexcept {
        return max_size_;
    }

    std::size_t MaxSize() const noexcept {
        return max_size_;
    }

private:
    void* free_list_ = nullptr;
    std::size_t size_ = 0;
    std::size_t max_size_ = 1;
};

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
