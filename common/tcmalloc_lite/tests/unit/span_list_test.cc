#include "internal/common.h"

#include <cstddef>
#include <cstdio>
#include <initializer_list>
#include <mutex>

namespace {

using te::mem::internal::Span;
using te::mem::internal::SpanList;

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

void CheckInvariants(
    const SpanList& list,
    std::initializer_list<Span*> expected) {
    const Span* const end = list.End();
    CHECK(end != nullptr);
    if (end == nullptr) {
        return;
    }

    CHECK(list.Empty() == (expected.size() == 0));
    CHECK(list.Begin() == end->next);
    if (expected.size() == 0) {
        CHECK(list.Begin() == end);
        CHECK(end->next == end);
        CHECK(end->prev == end);
        return;
    }

    const Span* const* const spans = expected.begin();
    CHECK(list.Begin() == spans[0]);
    CHECK(end->next == spans[0]);
    CHECK(end->prev == spans[expected.size() - 1]);

    const Span* current = list.Begin();
    for (std::size_t i = 0; i < expected.size(); ++i) {
        CHECK(current != nullptr);
        CHECK(current != end);
        if (current == nullptr || current == end) {
            return;
        }

        const Span* const expected_prev =
            i == 0 ? end : spans[i - 1];
        const Span* const expected_next =
            i + 1 == expected.size() ? end : spans[i + 1];
        CHECK(current == spans[i]);
        CHECK(current->prev == expected_prev);
        CHECK(current->next == expected_next);
        if (current->next != expected_next) {
            return;
        }
        current = current->next;
    }
    CHECK(current == end);

    current = end->prev;
    for (std::size_t i = expected.size(); i > 0; --i) {
        CHECK(current != nullptr);
        CHECK(current != end);
        if (current == nullptr || current == end) {
            return;
        }

        const std::size_t index = i - 1;
        const Span* const expected_prev =
            index == 0 ? end : spans[index - 1];
        const Span* const expected_next =
            index + 1 == expected.size() ? end : spans[index + 1];
        CHECK(current == spans[index]);
        CHECK(current->prev == expected_prev);
        CHECK(current->next == expected_next);
        if (current->prev != expected_prev) {
            return;
        }
        current = current->prev;
    }
    CHECK(current == end);
}

void CheckUnlinked(const Span& span) {
    CHECK(span.next == nullptr);
    CHECK(span.prev == nullptr);
}

void TestSpanDefaultsAndEmptyList() {
    const Span span;
    CHECK(span.page_id == 0);
    CHECK(span.num_pages == 0);
    CHECK(span.obj_size == 0);
    CHECK(span.use_count == 0);
    CHECK(span.is_used == false);
    CHECK(span.is_large == false);
    CHECK(span.free_list == nullptr);
    CHECK(span.next == nullptr);
    CHECK(span.prev == nullptr);

    SpanList list;
    CHECK(list.Empty());
    CHECK(list.Begin() == list.End());
    CHECK(list.PopFront() == nullptr);
    CheckInvariants(list, {});
}

void TestPushFront() {
    Span first;
    Span second;
    Span third;
    SpanList list;

    list.PushFront(&first);
    CheckInvariants(list, {&first});

    list.PushFront(&second);
    CheckInvariants(list, {&second, &first});

    list.PushFront(&third);
    CheckInvariants(list, {&third, &second, &first});
}

void TestInsertAtHeadMiddleAndTail() {
    Span first;
    Span second;
    Span middle;
    Span last;
    SpanList list;

    list.Insert(list.Begin(), &second);
    CheckInvariants(list, {&second});

    list.Insert(list.Begin(), &first);
    CheckInvariants(list, {&first, &second});

    list.Insert(list.End(), &last);
    CheckInvariants(list, {&first, &second, &last});

    Span* const tail = list.End()->prev;
    list.Insert(tail, &middle);
    CheckInvariants(list, {&first, &second, &middle, &last});
}

void TestEraseAtHeadMiddleAndTail() {
    Span first;
    Span middle;
    Span third;
    Span last;
    SpanList list;

    list.PushFront(&last);
    list.PushFront(&third);
    list.PushFront(&middle);
    list.PushFront(&first);
    CheckInvariants(list, {&first, &middle, &third, &last});

    list.Erase(&middle);
    CheckInvariants(list, {&first, &third, &last});
    CheckUnlinked(middle);

    list.Erase(&first);
    CheckInvariants(list, {&third, &last});
    CheckUnlinked(first);

    list.Erase(&last);
    CheckInvariants(list, {&third});
    CheckUnlinked(last);
}

void TestPopFrontUntilEmpty() {
    Span first;
    Span second;
    Span third;
    SpanList list;

    list.PushFront(&first);
    list.PushFront(&second);
    list.PushFront(&third);
    CheckInvariants(list, {&third, &second, &first});

    CHECK(list.PopFront() == &third);
    CheckInvariants(list, {&second, &first});
    CheckUnlinked(third);

    CHECK(list.PopFront() == &second);
    CheckInvariants(list, {&first});
    CheckUnlinked(second);

    CHECK(list.PopFront() == &first);
    CheckInvariants(list, {});
    CheckUnlinked(first);

    CHECK(list.PopFront() == nullptr);
    CheckInvariants(list, {});
}

void TestMutex() {
    SpanList list;
    {
        const std::lock_guard<std::mutex> lock(list.Mutex());
    }
    CHECK(list.Mutex().try_lock());
    list.Mutex().unlock();
}

}  // namespace

int main() {
    TestSpanDefaultsAndEmptyList();
    TestPushFront();
    TestInsertAtHeadMiddleAndTail();
    TestEraseAtHeadMiddleAndTail();
    TestPopFrontUntilEmpty();
    TestMutex();
    return g_failures == 0 ? 0 : 1;
}
