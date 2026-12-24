#include "internal/common.h"

#include <array>
#include <cstddef>
#include <cstdio>

namespace {

using te::mem::internal::FreeList;
using te::mem::internal::NextObj;
using te::mem::internal::SetNextObj;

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

constexpr std::size_t kNodeStride = 2 * sizeof(void*);

void TestSingleNodeOperations() {
    alignas(std::max_align_t)
        std::array<std::byte, 3 * kNodeStride> storage{};
    void* const first = storage.data();
    void* const second = storage.data() + kNodeStride;
    FreeList list;

    CHECK(list.Empty());
    CHECK(list.Size() == 0);
    list.Push(nullptr);
    CHECK(list.Empty());
    CHECK(list.Size() == 0);
    CHECK(list.Pop() == nullptr);

    list.Push(first);
    CHECK(!list.Empty());
    CHECK(list.Size() == 1);
    list.Push(second);
    CHECK(list.Size() == 2);
    CHECK(list.Pop() == second);
    CHECK(list.Size() == 1);
    CHECK(list.Pop() == first);
    CHECK(list.Empty());
    CHECK(list.Size() == 0);
    CHECK(list.Pop() == nullptr);
}

void LinkNodes(std::array<void*, 5>& nodes) noexcept {
    for (std::size_t i = 0; i + 1 < nodes.size(); ++i) {
        SetNextObj(nodes[i], nodes[i + 1]);
    }
    SetNextObj(nodes.back(), nullptr);
}

void TestPopRangeExactCount() {
    alignas(std::max_align_t)
        std::array<std::byte, 5 * kNodeStride> storage{};
    std::array<void*, 5> nodes{};
    for (std::size_t i = 0; i < nodes.size(); ++i) {
        nodes[i] = storage.data() + i * kNodeStride;
    }
    LinkNodes(nodes);

    FreeList list;
    list.PushRange(nodes.front(), nodes.back(), nodes.size());
    CHECK(list.Size() == 5);
    CHECK(!list.Empty());

    void* start = nodes.back();
    void* end = nodes.back();
    const std::size_t popped = list.PopRange(start, end, 2);
    CHECK(popped == 2);
    CHECK(start == nodes[0]);
    CHECK(end == nodes[1]);
    CHECK(NextObj(end) == nullptr);
    CHECK(list.Size() == 3);
    CHECK(!list.Empty());

    CHECK(list.PopRange(start, end, 3) == 3);
    CHECK(start == nodes[2]);
    CHECK(end == nodes[4]);
    CHECK(NextObj(end) == nullptr);
    CHECK(list.Size() == 0);
    CHECK(list.Empty());
}

void TestPopRangeLessThanRequested() {
    alignas(std::max_align_t)
        std::array<std::byte, 5 * kNodeStride> storage{};
    std::array<void*, 5> nodes{};
    for (std::size_t i = 0; i < nodes.size(); ++i) {
        nodes[i] = storage.data() + i * kNodeStride;
    }
    LinkNodes(nodes);

    FreeList list;
    list.PushRange(nodes.front(), nodes.back(), nodes.size());

    void* start = nodes.back();
    void* end = nodes.back();
    CHECK(list.PopRange(start, end, 100) == nodes.size());
    CHECK(start == nodes[0]);
    CHECK(end == nodes[4]);
    CHECK(NextObj(end) == nullptr);
    CHECK(list.Size() == 0);
    CHECK(list.Empty());
}

void TestEmptyAndZeroCountPopRange() {
    alignas(std::max_align_t)
        std::array<std::byte, 2 * kNodeStride> storage{};
    void* const first = storage.data();
    void* const second = storage.data() + kNodeStride;
    FreeList list;
    void* start = first;
    void* end = second;

    CHECK(list.PopRange(start, end, 3) == 0);
    CHECK(start == nullptr);
    CHECK(end == nullptr);
    CHECK(list.Size() == 0);
    CHECK(list.Empty());

    list.Push(first);
    start = first;
    end = first;
    CHECK(list.PopRange(start, end, 0) == 0);
    CHECK(start == nullptr);
    CHECK(end == nullptr);
    CHECK(list.Size() == 1);
    CHECK(!list.Empty());
    CHECK(list.Pop() == first);
    CHECK(list.Empty());
}

void TestMaxSize() {
    FreeList list;
    CHECK(list.MaxSize() == 1);

    std::size_t& max_size = list.MaxSize();
    max_size = 17;
    CHECK(list.MaxSize() == 17);

    const FreeList& const_list = list;
    CHECK(const_list.MaxSize() == 17);
}

void TestUnalignedStorage() {
    alignas(std::max_align_t)
        std::array<std::byte, 2 * sizeof(void*) + 1> storage{};
    void* const node = storage.data() + 1;
    FreeList list;

    list.Push(node);
    CHECK(list.Size() == 1);
    CHECK(list.Pop() == node);
    CHECK(list.Empty());
}

}  // namespace

int main() {
    TestSingleNodeOperations();
    TestPopRangeExactCount();
    TestPopRangeLessThanRequested();
    TestEmptyAndZeroCountPopRange();
    TestMaxSize();
    TestUnalignedStorage();
    return g_failures == 0 ? 0 : 1;
}
