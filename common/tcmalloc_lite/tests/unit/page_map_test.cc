#include "internal/page_map.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <thread>
#include <type_traits>

#include <sys/mman.h>
#include <unordered_map>

namespace {

using te::mem::internal::kPageShift;
using te::mem::internal::kPageSize;
using te::mem::internal::PageId;
using te::mem::internal::PageMap;
using te::mem::internal::RadixPageMap;
using te::mem::internal::SetMmapHookForTesting;
using te::mem::internal::Span;

// Local reference implementation kept for transition-layer parity tests.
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
        const auto it = entries_.find(id);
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

int g_failures = 0;

void FailingCheck(const char* file, int line, const char* expression) {
    std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", file, line, expression);
    ++g_failures;
}

#define CHECK(condition)                                                       \
    do {                                                                       \
        if (!(condition)) {                                                    \
            FailingCheck(__FILE__, __LINE__, #condition);                      \
        }                                                                      \
    } while (false)

void TestSinglePageOperations() {
    HashPageMap map;
    Span original;
    Span replacement;
    constexpr PageId kId = 17;

    CHECK(map.Get(kId) == nullptr);

    map.Set(kId, &original);
    CHECK(map.Get(kId) == &original);
    CHECK(map.Size() == 1);

    map.Set(kId, &replacement);
    CHECK(map.Get(kId) == &replacement);
    CHECK(map.Size() == 1);

    map.Erase(kId);
    CHECK(map.Get(kId) == nullptr);
    CHECK(map.Size() == 0);
}

void TestNullValueErasesEntry() {
    HashPageMap map;
    Span span;
    constexpr PageId kId = 23;

    map.Set(kId, &span);
    CHECK(map.Size() == 1);

    map.Set(kId, nullptr);
    CHECK(map.Get(kId) == nullptr);
    CHECK(map.Size() == 0);

    map.Set(kId, nullptr);
    CHECK(map.Get(kId) == nullptr);
    CHECK(map.Size() == 0);
}

void TestUpdateExisting() {
    HashPageMap map;
    Span original;
    Span replacement;
    constexpr PageId kId = 29;

    map.Set(kId, &original);
    map.UpdateExisting(kId, &replacement);

    CHECK(map.Get(kId) == &replacement);
    CHECK(map.Size() == 1);
}

void TestRangeOperations() {
    HashPageMap map;
    Span span;
    constexpr PageId kStart = 100;
    constexpr std::size_t kNumPages = 5;

    map.SetRange(kStart, kNumPages, &span);
    CHECK(map.Size() == kNumPages);
    CHECK(map.Get(kStart) == &span);
    CHECK(map.Get(kStart + 2) == &span);
    CHECK(map.Get(kStart + kNumPages - 1) == &span);
    CHECK(map.Get(kStart - 1) == nullptr);
    CHECK(map.Get(kStart + kNumPages) == nullptr);

    map.EraseRange(kStart, kNumPages);
    CHECK(map.Size() == 0);
    for (PageId id = kStart; id < kStart + kNumPages; ++id) {
        CHECK(map.Get(id) == nullptr);
    }
}

void TestAddressToPageIdRoundTrip() {
    alignas(kPageSize)
        std::array<std::byte, 3 * kPageSize> storage{};
    HashPageMap map;
    Span span;

    const PageId start =
        reinterpret_cast<std::uintptr_t>(storage.data()) >> kPageShift;
    map.SetRange(start, 3, &span);

    const PageId first_page =
        reinterpret_cast<std::uintptr_t>(storage.data()) >> kPageShift;
    const PageId interior_page =
        reinterpret_cast<std::uintptr_t>(
            storage.data() + kPageSize + kPageSize / 2) >>
        kPageShift;
    const PageId last_page =
        reinterpret_cast<std::uintptr_t>(storage.data() + storage.size() - 1) >>
        kPageShift;

    CHECK(map.Get(first_page) == &span);
    CHECK(map.Get(interior_page) == &span);
    CHECK(map.Get(last_page) == &span);
}

void TestEraseMissingKey() {
    HashPageMap map;
    Span span;

    map.Set(31, &span);
    map.Erase(32);

    CHECK(map.Size() == 1);
    CHECK(map.Get(31) == &span);
}

void TestRangeHelpersDoNotWrap() {
    HashPageMap map;
    Span span;
    Span wrapped;
    constexpr PageId kMaximum = std::numeric_limits<PageId>::max();

    map.Set(0, &wrapped);
    map.SetRange(kMaximum, 3, &span);

    CHECK(map.Size() == 2);
    CHECK(map.Get(kMaximum) == &span);
    CHECK(map.Get(0) == &wrapped);

    map.EraseRange(kMaximum, 3);
    CHECK(map.Size() == 1);
    CHECK(map.Get(kMaximum) == nullptr);
    CHECK(map.Get(0) == &wrapped);
}

void TestRadixSinglePageOperations() {
    RadixPageMap map;
    Span original;
    Span replacement;
    constexpr PageId kId = 17;
    constexpr PageId kMissingId = 18;

    CHECK(map.Get(kId) == nullptr);
    map.UpdateExisting(kMissingId, &original);
    CHECK(map.Get(kMissingId) == nullptr);
    CHECK(map.Size() == 0);

    map.Set(kId, &original);
    CHECK(map.Get(kId) == &original);
    CHECK(map.Size() == 1);

    map.UpdateExisting(kId, &replacement);
    CHECK(map.Get(kId) == &replacement);
    CHECK(map.Size() == 1);

    map.Set(kId, &original);
    CHECK(map.Get(kId) == &original);
    CHECK(map.Size() == 1);

    map.Set(kId, nullptr);
    CHECK(map.Get(kId) == nullptr);
    CHECK(map.Size() == 0);

    map.Set(kId, nullptr);
    CHECK(map.Get(kId) == nullptr);
    CHECK(map.Size() == 0);

    map.Set(kId, &original);
    map.Erase(kId);
    CHECK(map.Get(kId) == nullptr);
    CHECK(map.Size() == 0);
    map.Erase(kId);
    CHECK(map.Get(kId) == nullptr);
}

void TestRadixNodeBoundariesAndTopPageId() {
    RadixPageMap map;
    std::array<Span, 6> spans{};
    constexpr PageId kMiddleBoundary = PageId{1} << 24;
    constexpr std::array<PageId, 6> kIds{
        0,
        RadixPageMap::kLevelSize - 1,
        RadixPageMap::kLevelSize,
        kMiddleBoundary - 1,
        kMiddleBoundary,
        RadixPageMap::kValidPageIdMask,
    };

    for (std::size_t i = 0; i < kIds.size(); ++i) {
        map.Set(kIds[i], &spans[i]);
    }
    for (std::size_t i = 0; i < kIds.size(); ++i) {
        CHECK(map.Get(kIds[i]) == &spans[i]);
    }
    CHECK(map.Size() == kIds.size());
    CHECK(map.Get(kMiddleBoundary - 1) != map.Get(kMiddleBoundary));

    for (std::size_t i = 0; i < kIds.size(); ++i) {
        map.Erase(kIds[i]);
    }
    for (PageId id : kIds) {
        CHECK(map.Get(id) == nullptr);
    }
    CHECK(map.Size() == 0);
}

void TestRadixRangeAcrossNodeBoundary() {
    RadixPageMap map;
    Span span;
    constexpr PageId kStart = 4090;
    constexpr std::size_t kNumPages = 16;

    map.SetRange(kStart, kNumPages, &span);
    CHECK(map.Size() == kNumPages);
    CHECK(map.Get(kStart - 1) == nullptr);
    for (PageId id = kStart; id < kStart + kNumPages; ++id) {
        CHECK(map.Get(id) == &span);
    }
    CHECK(map.Get(kStart + kNumPages) == nullptr);

    map.EraseRange(kStart, kNumPages);
    CHECK(map.Size() == 0);
    for (PageId id = kStart; id < kStart + kNumPages; ++id) {
        CHECK(map.Get(id) == nullptr);
    }
}

void TestRadixRangeStopsAtTopPageId() {
    RadixPageMap map;
    Span span;
    constexpr PageId kMaximum = RadixPageMap::kValidPageIdMask;

    map.SetRange(kMaximum, 3, &span);
    CHECK(map.Size() == 1);
    CHECK(map.Get(kMaximum) == &span);

    map.EraseRange(kMaximum, 3);
    CHECK(map.Size() == 0);
    CHECK(map.Get(kMaximum) == nullptr);
}

void TestRadixRejectsOutOfRangePageId() {
#ifdef NDEBUG
    RadixPageMap map;
    Span span;
    constexpr PageId kInvalid = RadixPageMap::kValidPageIdMask + 1;

    map.Set(kInvalid, &span);
    map.UpdateExisting(kInvalid, &span);
    map.SetRange(kInvalid, 2, &span);
    CHECK(map.Get(kInvalid) == nullptr);
    map.Erase(kInvalid);
    map.EraseRange(kInvalid, 2);
    CHECK(map.Size() == 0);
#endif
}

void* FailMmap(std::size_t) noexcept {
    return MAP_FAILED;
}

class MmapHookGuard {
public:
    explicit MmapHookGuard(te::mem::internal::MmapFn hook) noexcept
        : previous_hook_(SetMmapHookForTesting(hook)) {}

    ~MmapHookGuard() noexcept {
        (void)SetMmapHookForTesting(previous_hook_);
    }

    MmapHookGuard(const MmapHookGuard&) = delete;
    MmapHookGuard& operator=(const MmapHookGuard&) = delete;

private:
    te::mem::internal::MmapFn previous_hook_;
};

void TestRadixTrySetAllocationFailure() {
    RadixPageMap map;
    Span existing;
    Span allocation;
    constexpr PageId kExistingId = 17;
    constexpr PageId kNewId = PageId{1} << 24;

    map.Set(kExistingId, &existing);
    CHECK(map.Size() == 1);

    const MmapHookGuard hook_guard(&FailMmap);
    CHECK(!map.TrySet(kNewId, &allocation));
    CHECK(map.Get(kNewId) == nullptr);
    CHECK(map.Get(kExistingId) == &existing);
    CHECK(map.Size() == 1);
}

void TestRadixConcurrentReadWrite() {
    RadixPageMap map;
    Span original;
    Span replacement;
    constexpr PageId kMiddleBoundary = PageId{1} << 24;
    constexpr std::array<PageId, 6> kIds{
        0,
        RadixPageMap::kLevelSize - 1,
        RadixPageMap::kLevelSize,
        kMiddleBoundary - 1,
        kMiddleBoundary,
        RadixPageMap::kValidPageIdMask,
    };

    std::atomic<bool> start{false};
    std::atomic<bool> done{false};
    std::array<bool, 4> reader_results{};
    std::array<std::thread, 4> readers;

    for (std::size_t i = 0; i < readers.size(); ++i) {
        readers[i] = std::thread([&, i] {
            while (!start.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }

            bool valid = true;
            while (!done.load(std::memory_order_acquire)) {
                for (PageId id : kIds) {
                    Span* const span = map.Get(id);
                    valid = valid &&
                        (span == nullptr || span == &original ||
                         span == &replacement);
                }
            }
            reader_results[i] = valid;
        });
    }

    start.store(true, std::memory_order_release);
    constexpr std::size_t kIterations = 100000;
    for (std::size_t i = 0; i < kIterations; ++i) {
        const PageId id = kIds[i % kIds.size()];
        map.Set(id, &original);
        map.UpdateExisting(id, &replacement);
        if (i % 7 == 0) {
            map.Erase(id);
        }
    }
    done.store(true, std::memory_order_release);

    for (std::thread& reader : readers) {
        reader.join();
    }
    for (bool result : reader_results) {
        CHECK(result);
    }
    for (PageId id : kIds) {
        map.Erase(id);
    }
    CHECK(map.Size() == 0);
}

static_assert(std::is_same<PageMap, RadixPageMap>::value,
              "PageMap must alias RadixPageMap");
static_assert(RadixPageMap::kAddressBits == 48,
              "RadixPageMap must cover 48-bit addresses");
static_assert(RadixPageMap::kPageIdBits == 36,
              "RadixPageMap must cover 36-bit page IDs");
static_assert(RadixPageMap::kLevelBits == 12,
              "Each RadixPageMap level must use 12 bits");
static_assert(RadixPageMap::kLevelSize == 4096,
              "Each RadixPageMap level must have 4096 entries");
static_assert(RadixPageMap::kNodePages == 8,
              "Each RadixPageMap node must occupy eight pages");

}  // namespace

int main() {
    TestSinglePageOperations();
    TestNullValueErasesEntry();
    TestUpdateExisting();
    TestRangeOperations();
    TestAddressToPageIdRoundTrip();
    TestEraseMissingKey();
    TestRangeHelpersDoNotWrap();
    TestRadixSinglePageOperations();
    TestRadixNodeBoundariesAndTopPageId();
    TestRadixRangeAcrossNodeBoundary();
    TestRadixRangeStopsAtTopPageId();
    TestRadixRejectsOutOfRangePageId();
    TestRadixTrySetAllocationFailure();
    TestRadixConcurrentReadWrite();
    return g_failures == 0 ? 0 : 1;
}
