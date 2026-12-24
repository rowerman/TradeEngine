#ifndef TE_MEM_INTERNAL_PAGE_MAP_H_
#define TE_MEM_INTERNAL_PAGE_MAP_H_

#include "internal/common.h"

#include <array>
#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <new>
#include <unordered_map>

namespace te::mem::internal {

// Retained for direct transition-layer tests; PageCache uses RadixPageMap.
class HashPageMap {
public:
    void Set(PageId id, Span* span) {
        if (span == nullptr) {
            Erase(id);
            return;
        }
        entries_[id] = span;
    }

    void UpdateExisting(PageId id, Span* span) noexcept {
        assert(span != nullptr);
        const auto it = entries_.find(id);
        assert(it != entries_.end());
        if (it != entries_.end()) {
            it->second = span;
        }
    }

    Span* Get(PageId id) const noexcept {
        const auto it = entries_.find(id);
        return it == entries_.end() ? nullptr : it->second;
    }

    void Erase(PageId id) noexcept {
        entries_.erase(id);
    }

    void SetRange(PageId start, std::size_t num_pages, Span* span) {
        PageId id = start;
        for (std::size_t remaining = num_pages; remaining != 0; --remaining) {
            Set(id, span);
            if (id == std::numeric_limits<PageId>::max()) {
                break;
            }
            ++id;
        }
    }

    void EraseRange(PageId start, std::size_t num_pages) noexcept {
        PageId id = start;
        for (std::size_t remaining = num_pages; remaining != 0; --remaining) {
            Erase(id);
            if (id == std::numeric_limits<PageId>::max()) {
                break;
            }
            ++id;
        }
    }

    std::size_t Size() const noexcept {
        return entries_.size();
    }

private:
    std::unordered_map<PageId, Span*> entries_;
};

class RadixPageMap {
private:
    using Level3Node = std::array<std::atomic<Span*>, 4096>;
    using Level2Node = std::array<std::atomic<Level3Node*>, 4096>;

    // Writers must be externally serialized, for example by
    // PageCache::mutex_. Get is lock-free for any number of concurrent readers.
public:
    static constexpr std::size_t kAddressBits = 48;
    static constexpr std::size_t kPageIdBits = kAddressBits - kPageShift;
    static constexpr std::size_t kLevelBits = 12;
    static constexpr std::size_t kLevelSize = std::size_t{1} << kLevelBits;
    static constexpr std::size_t kLevelMask = kLevelSize - 1;
    static constexpr std::uintptr_t kValidPageIdMask =
        (std::uintptr_t{1} << kPageIdBits) - 1;
    static constexpr std::size_t kNodePages =
        (kLevelSize * sizeof(std::atomic<Level3Node*>)) / kPageSize;

    static_assert(kPageIdBits == kLevelBits * 3,
                  "Page IDs must use three 12-bit levels");
    static_assert(kNodePages == 8,
                  "Each radix node must occupy exactly eight pages");
    static_assert(sizeof(Level2Node) == kNodePages * kPageSize,
                  "Level 2 nodes must be eight pages");
    static_assert(sizeof(Level3Node) == kNodePages * kPageSize,
                  "Level 3 nodes must be eight pages");
    static_assert(std::atomic<Level2Node*>::is_always_lock_free,
                  "Level 1 entries must be lock-free");
    static_assert(std::atomic<Level3Node*>::is_always_lock_free,
                  "Level 2 entries must be lock-free");
    static_assert(std::atomic<Span*>::is_always_lock_free,
                  "Leaf entries must be lock-free");

    void Set(PageId id, Span* span) noexcept {
        (void)TrySet(id, span);
    }

    bool TrySet(PageId id, Span* span) noexcept {
        if (!IsValidPageId(id)) {
            return false;
        }
        if (span == nullptr) {
            Erase(id);
            return true;
        }

        Level3Node* const level3 = PrepareLeaf(id);
        if (level3 == nullptr) {
            return false;
        }
        StoreLeaf(level3, Level3Index(id), span);
        return true;
    }

    void UpdateExisting(PageId id, Span* span) noexcept {
        if (!IsValidPageId(id)) {
            return;
        }

        Level3Node* const level3 = FindLevel3(id);
        if (level3 == nullptr) {
            return;
        }
        StoreLeaf(level3, Level3Index(id), span);
    }

    Span* Get(PageId id) const noexcept {
        if (!IsValidPageId(id)) {
            return nullptr;
        }

        const Level2Node* const level2 =
            root_[Level1Index(id)].load(std::memory_order_acquire);
        if (level2 == nullptr) {
            return nullptr;
        }

        const Level3Node* const level3 =
            (*level2)[Level2Index(id)].load(std::memory_order_acquire);
        if (level3 == nullptr) {
            return nullptr;
        }

        return (*level3)[Level3Index(id)].load(std::memory_order_acquire);
    }

    void Erase(PageId id) noexcept {
        if (!IsValidPageId(id)) {
            return;
        }

        Level3Node* const level3 = FindLevel3(id);
        if (level3 != nullptr) {
            StoreLeaf(level3, Level3Index(id), nullptr);
        }
    }

    void SetRange(
        PageId start,
        std::size_t num_pages,
        Span* span) noexcept {
        if (span == nullptr) {
            EraseRange(start, num_pages);
            return;
        }
        if (!IsValidPageId(start)) {
            return;
        }

        PageId id = start;
        for (std::size_t remaining = num_pages; remaining != 0; --remaining) {
            Set(id, span);
            if (id == kValidPageIdMask) {
                break;
            }
            ++id;
        }
    }

    // Returns false without changing page entries if any ID is invalid or a
    // radix node cannot be allocated.
    bool TrySetRange(
        PageId start,
        std::size_t num_pages,
        Span* span) noexcept {
        if (!IsValidPageId(start) ||
            num_pages >
                static_cast<std::size_t>(kValidPageIdMask - start) + 1) {
            return false;
        }
        if (span == nullptr) {
            EraseRange(start, num_pages);
            return true;
        }

        // Prepare every path before changing leaves so allocation failure
        // leaves the visible map unchanged.
        PageId id = start;
        for (std::size_t remaining = num_pages; remaining != 0; --remaining) {
            if (PrepareLeaf(id) == nullptr) {
                return false;
            }
            ++id;
        }

        id = start;
        for (std::size_t remaining = num_pages; remaining != 0; --remaining) {
            Level3Node* const level3 = FindLevel3(id);
            assert(level3 != nullptr);
            StoreLeaf(level3, Level3Index(id), span);
            ++id;
        }
        return true;
    }

    void EraseRange(PageId start, std::size_t num_pages) noexcept {
        if (!IsValidPageId(start)) {
            return;
        }

        PageId id = start;
        for (std::size_t remaining = num_pages; remaining != 0; --remaining) {
            Erase(id);
            if (id == kValidPageIdMask) {
                break;
            }
            ++id;
        }
    }

    std::size_t Size() const noexcept {
        return size_.load(std::memory_order_relaxed);
    }

private:
    static std::size_t Level1Index(PageId id) noexcept {
        return static_cast<std::size_t>(
            (id >> (kLevelBits * 2)) & kLevelMask);
    }

    static std::size_t Level2Index(PageId id) noexcept {
        return static_cast<std::size_t>((id >> kLevelBits) & kLevelMask);
    }

    static std::size_t Level3Index(PageId id) noexcept {
        return static_cast<std::size_t>(id & kLevelMask);
    }

    static bool IsValidPageId(PageId id) noexcept {
        return (id >> kPageIdBits) == 0;
    }

    template <typename Node>
    static Node* AllocateNode() noexcept {
        void* const storage = SystemAlloc(kNodePages);
        if (storage == nullptr) {
            return nullptr;
        }
        return ::new (storage) Node{};
    }

    Level2Node* GetOrCreateRootEntry(std::size_t index) noexcept {
        Level2Node* level2 =
            root_[index].load(std::memory_order_acquire);
        if (level2 != nullptr) {
            return level2;
        }

        level2 = AllocateNode<Level2Node>();
        if (level2 != nullptr) {
            root_[index].store(level2, std::memory_order_release);
        }
        return level2;
    }

    static Level3Node* GetOrCreateLevel2Entry(
        Level2Node* level2,
        std::size_t index) noexcept {
        Level3Node* level3 =
            (*level2)[index].load(std::memory_order_acquire);
        if (level3 != nullptr) {
            return level3;
        }

        level3 = AllocateNode<Level3Node>();
        if (level3 != nullptr) {
            (*level2)[index].store(level3, std::memory_order_release);
        }
        return level3;
    }

    Level3Node* FindLevel3(PageId id) noexcept {
        Level2Node* const level2 =
            root_[Level1Index(id)].load(std::memory_order_acquire);
        if (level2 == nullptr) {
            return nullptr;
        }
        return (*level2)[Level2Index(id)].load(std::memory_order_acquire);
    }

    Level3Node* PrepareLeaf(PageId id) noexcept {
        Level2Node* const level2 =
            GetOrCreateRootEntry(Level1Index(id));
        if (level2 == nullptr) {
            return nullptr;
        }
        return GetOrCreateLevel2Entry(level2, Level2Index(id));
    }

    void StoreLeaf(
        Level3Node* level3,
        std::size_t index,
        Span* span) noexcept {
        Span* const previous =
            (*level3)[index].load(std::memory_order_relaxed);
        (*level3)[index].store(span, std::memory_order_release);
        if ((previous == nullptr) != (span == nullptr)) {
            if (span == nullptr) {
                size_.fetch_sub(1, std::memory_order_relaxed);
            } else {
                size_.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }

    std::array<std::atomic<Level2Node*>, kLevelSize> root_{};
    std::atomic<std::size_t> size_{0};
};

using PageMap = RadixPageMap;

}  // namespace te::mem::internal

#endif  // TE_MEM_INTERNAL_PAGE_MAP_H_
