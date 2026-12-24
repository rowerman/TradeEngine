#ifndef TE_MEM_INTERNAL_PAGE_MAP_H_
#define TE_MEM_INTERNAL_PAGE_MAP_H_

#include "internal/common.h"

#include <cstddef>
#include <limits>
#include <unordered_map>

namespace te::mem::internal {

// Phase 1-2 transitional scaffold only. PageCache must externally synchronize
// all operations with L_page while holding L_bucket[i] first
// (L_bucket[i] -> L_page). This implementation allocates through
// std::unordered_map and is therefore incompatible with overriding global
// operator new/delete. Phase 3 (F3.2) replaces it with the lock-free,
// three-level atomic RadixPageMap.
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

using PageMap = HashPageMap;

}  // namespace te::mem::internal

#endif  // TE_MEM_INTERNAL_PAGE_MAP_H_
