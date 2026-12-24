#include "internal/page_map.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <type_traits>

namespace {

using te::mem::internal::HashPageMap;
using te::mem::internal::kPageShift;
using te::mem::internal::kPageSize;
using te::mem::internal::PageId;
using te::mem::internal::PageMap;
using te::mem::internal::Span;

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

static_assert(std::is_same<PageMap, HashPageMap>::value,
              "Phase 1-2 PageMap must alias HashPageMap");

}  // namespace

int main() {
    TestSinglePageOperations();
    TestNullValueErasesEntry();
    TestUpdateExisting();
    TestRangeOperations();
    TestAddressToPageIdRoundTrip();
    TestEraseMissingKey();
    TestRangeHelpersDoNotWrap();
    return g_failures == 0 ? 0 : 1;
}
