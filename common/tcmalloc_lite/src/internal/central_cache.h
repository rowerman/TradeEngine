#ifndef TE_MEM_INTERNAL_CENTRAL_CACHE_H_
#define TE_MEM_INTERNAL_CENTRAL_CACHE_H_

#include "internal/common.h"

#include <cassert>
#include <cstddef>
#include <mutex>

namespace te::mem::internal {

class CentralCache {
public:
    static CentralCache& GetInstance() noexcept;

    Span* GetOneSpan(SpanList& list, std::size_t size);
    std::size_t FetchRangeObj(void*& start, void*& end,
                              std::size_t batch_num, std::size_t size);
    void ReleaseListToSpans(void* start, std::size_t size) noexcept;
    SpanList& BucketList(std::size_t index) noexcept {
        assert(index < kNumFreeLists);
        return span_lists_[index];
    }

    CentralCache(const CentralCache&) = delete;
    CentralCache& operator=(const CentralCache&) = delete;
    CentralCache(CentralCache&&) = delete;
    CentralCache& operator=(CentralCache&&) = delete;

private:
    CentralCache() noexcept = default;
    ~CentralCache() = default;

    SpanList span_lists_[kNumFreeLists];
};

}  // namespace te::mem::internal

#endif  // TE_MEM_INTERNAL_CENTRAL_CACHE_H_
