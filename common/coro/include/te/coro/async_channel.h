#pragma once

#include <coroutine>
#include <cstddef>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>

namespace te::coro {

// Bounded, thread-safe asynchronous MPMC channel using a short critical section
// (`std::mutex`) and out-of-lock coroutine resumption.
//
// Key design properties:
//   - `capacity` must be strictly greater than 0 (throws `std::invalid_argument`
//     otherwise).
//   - Pre-allocated fixed-size ring buffer (`std::vector<std::optional<T>>`):
//     `Send()` / `Receive()` hot paths perform zero heap allocations,
//     eliminating `std::bad_alloc` inside critical sections. Popped slots are
//     immediately `reset()` to destroy moved-from elements promptly.
//     For strong exception safety during element moves, `T` is recommended to
//     satisfy `std::is_nothrow_move_constructible_v<T>`.
//   - Direct handoff: when a receiver is already suspended, `Send()` transfers
//     the value directly into the receiver's awaiter without touching the
//     buffer (supporting move-only and non-default-constructible `T`).
//   - FIFO ordering for buffered items, waiting senders, and waiting receivers.
//   - Lock-free-of-reentrancy: `resume()` is NEVER called while holding `mu_`.
//   - Destruction-on-resume safety: after releasing `mu_`, `await_suspend()` and
//     `Close()` never access `this` again (and `Close()` reads `next_` and
//     `continuation_` before calling `resume()`). A resumed coroutine may
//     therefore safely destroy the `AsyncChannel` immediately.
//   - Allocation-free, `noexcept` `Close()`: waiter queues are intrusive singly-
//     linked lists detached in O(1) under the lock and resumed after unlocking.
//
// Lifetime precondition:
//   A coroutine suspended on `Send()` or `Receive()` stores its intrusive
//   waiter node inside its coroutine frame and MUST NOT be destroyed before it
//   is resumed by a peer operation or woken by `Close()`.
//
// Resumed waiters execute synchronously on the caller that unblocks them.
// Callers needing a specific execution context should `co_await SwitchTo(exec)`
// after waking up.
template <typename T>
class AsyncChannel {
    static_assert(!std::is_void_v<T> && !std::is_reference_v<T> &&
                      !std::is_const_v<T>,
                  "AsyncChannel<T> requires a non-void, non-reference, "
                  "non-const value type T");

private:
    template <typename Node>
    struct WaiterQueue {
        Node* head = nullptr;
        Node* tail = nullptr;

        [[nodiscard]] bool Empty() const noexcept { return head == nullptr; }

        void PushBack(Node* node) noexcept {
            node->next_ = nullptr;
            if (tail == nullptr) {
                head = node;
                tail = node;
            } else {
                tail->next_ = node;
                tail = node;
            }
        }

        Node* PopFront() noexcept {
            if (head == nullptr) {
                return nullptr;
            }
            Node* node = head;
            head = head->next_;
            if (head == nullptr) {
                tail = nullptr;
            }
            node->next_ = nullptr;
            return node;
        }

        Node* DetachAll() noexcept {
            Node* detached = head;
            head = nullptr;
            tail = nullptr;
            return detached;
        }
    };

public:
    class ReceiveAwaiter {
    public:
        explicit ReceiveAwaiter(AsyncChannel* channel) noexcept
            : channel_(channel) {}

        ReceiveAwaiter(const ReceiveAwaiter&) = delete;
        ReceiveAwaiter& operator=(const ReceiveAwaiter&) = delete;
        ReceiveAwaiter(ReceiveAwaiter&&) = delete;
        ReceiveAwaiter& operator=(ReceiveAwaiter&&) = delete;

        bool await_ready() const noexcept { return false; }

        bool await_suspend(std::coroutine_handle<> continuation) {
            std::coroutine_handle<> to_resume{};
            {
                std::lock_guard<std::mutex> lock(channel_->mu_);
                if (channel_->size_ > 0) {
                    channel_->PopBufferInto(result_);
                    if (!channel_->send_waiters_.Empty()) {
                        // Pre-allocated ring buffer cannot throw bad_alloc;
                        // pop waiter only after emplace succeeds in case T's
                        // move constructor throws.
                        SendAwaiter* sender = channel_->send_waiters_.head;
                        channel_->PushBuffer(std::move(sender->value_));
                        channel_->send_waiters_.PopFront();
                        sender->sent_ = true;
                        to_resume = sender->continuation_;
                    }
                } else if (!channel_->send_waiters_.Empty()) {
                    // Defensive direct handoff if buffer is empty while a
                    // sender is waiting.
                    SendAwaiter* sender = channel_->send_waiters_.head;
                    result_.emplace(std::move(sender->value_));
                    channel_->send_waiters_.PopFront();
                    sender->sent_ = true;
                    to_resume = sender->continuation_;
                } else if (channel_->closed_) {
                    result_.reset();
                } else {
                    continuation_ = continuation;
                    channel_->recv_waiters_.PushBack(this);
                    return true;
                }
            }
            if (to_resume) {
                to_resume.resume();
                // Do NOT access `channel_` or `sender` after resume().
            }
            return false;
        }

        [[nodiscard]] std::optional<T> await_resume() noexcept(
            std::is_nothrow_move_constructible_v<T>) {
            return std::move(result_);
        }

    private:
        friend class AsyncChannel;

        AsyncChannel* channel_;
        std::optional<T> result_{};
        std::coroutine_handle<> continuation_{};
        ReceiveAwaiter* next_ = nullptr;
    };

    class SendAwaiter {
    public:
        SendAwaiter(AsyncChannel* channel, T value) noexcept(
            std::is_nothrow_move_constructible_v<T>)
            : channel_(channel), value_(std::move(value)) {}

        SendAwaiter(const SendAwaiter&) = delete;
        SendAwaiter& operator=(const SendAwaiter&) = delete;
        SendAwaiter(SendAwaiter&&) = delete;
        SendAwaiter& operator=(SendAwaiter&&) = delete;

        bool await_ready() const noexcept { return false; }

        bool await_suspend(std::coroutine_handle<> continuation) {
            std::coroutine_handle<> to_resume{};
            {
                std::lock_guard<std::mutex> lock(channel_->mu_);
                if (channel_->closed_) {
                    sent_ = false;
                } else if (!channel_->recv_waiters_.Empty()) {
                    // Direct handoff: pop only after emplace succeeds so a
                    // throwing move constructor leaves the receiver queued.
                    ReceiveAwaiter* recv = channel_->recv_waiters_.head;
                    recv->result_.emplace(std::move(value_));
                    channel_->recv_waiters_.PopFront();
                    sent_ = true;
                    to_resume = recv->continuation_;
                } else if (channel_->size_ < channel_->capacity_ &&
                           channel_->send_waiters_.Empty()) {
                    channel_->PushBuffer(std::move(value_));
                    sent_ = true;
                } else {
                    continuation_ = continuation;
                    channel_->send_waiters_.PushBack(this);
                    return true;
                }
            }
            if (to_resume) {
                to_resume.resume();
                // Do NOT access `channel_` or `recv` after resume().
            }
            return false;
        }

        [[nodiscard]] bool await_resume() const noexcept { return sent_; }

    private:
        friend class AsyncChannel;

        AsyncChannel* channel_;
        T value_;
        std::coroutine_handle<> continuation_{};
        SendAwaiter* next_ = nullptr;
        bool sent_ = false;
    };

    explicit AsyncChannel(std::size_t capacity) : capacity_(capacity) {
        if (capacity_ == 0) {
            throw std::invalid_argument(
                "AsyncChannel capacity must be greater than 0");
        }
        buffer_.resize(capacity_);
    }

    ~AsyncChannel() = default;

    // Non-copyable and non-movable because waiters hold raw pointers to `this`.
    AsyncChannel(const AsyncChannel&) = delete;
    AsyncChannel& operator=(const AsyncChannel&) = delete;
    AsyncChannel(AsyncChannel&&) = delete;
    AsyncChannel& operator=(AsyncChannel&&) = delete;

    // Sends `value` into the channel. Returns `true` if delivered (directly to
    // a waiting receiver or into the buffer), or `false` if the channel is
    // closed (or closed while waiting).
    [[nodiscard]] SendAwaiter Send(T value) noexcept(
        std::is_nothrow_move_constructible_v<T>) {
        return SendAwaiter{this, std::move(value)};
    }

    // Receives the next value in FIFO order. Once closed, buffered items are
    // drained first; subsequent calls return `std::nullopt`.
    [[nodiscard]] ReceiveAwaiter Receive() noexcept {
        return ReceiveAwaiter{this};
    }

    // Idempotently closes the channel and wakes all suspended senders (with
    // `false`) and receivers (with `std::nullopt`) outside the lock.
    void Close() noexcept {
        SendAwaiter* senders = nullptr;
        ReceiveAwaiter* receivers = nullptr;
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (closed_) {
                return;
            }
            closed_ = true;
            senders = send_waiters_.DetachAll();
            receivers = recv_waiters_.DetachAll();
        }

        // Do NOT access `this` past this point; a resumed waiter may destroy
        // the channel immediately. Always read `next_` and `continuation_`
        // before calling `resume()`.
        while (senders != nullptr) {
            SendAwaiter* next = senders->next_;
            senders->next_ = nullptr;
            senders->sent_ = false;
            std::coroutine_handle<> continuation = senders->continuation_;
            senders = next;
            if (continuation) {
                continuation.resume();
            }
        }

        while (receivers != nullptr) {
            ReceiveAwaiter* next = receivers->next_;
            receivers->next_ = nullptr;
            receivers->result_.reset();
            std::coroutine_handle<> continuation = receivers->continuation_;
            receivers = next;
            if (continuation) {
                continuation.resume();
            }
        }
    }

    [[nodiscard]] std::size_t Capacity() const noexcept { return capacity_; }

    [[nodiscard]] bool IsClosed() const noexcept {
        std::lock_guard<std::mutex> lock(mu_);
        return closed_;
    }

    [[nodiscard]] std::size_t Size() const noexcept {
        std::lock_guard<std::mutex> lock(mu_);
        return size_;
    }

private:
    void PushBuffer(T&& value) noexcept(
        std::is_nothrow_move_constructible_v<T>) {
        const std::size_t tail = (head_ + size_) % capacity_;
        buffer_[tail].emplace(std::move(value));
        ++size_;
    }

    void PopBufferInto(std::optional<T>& out) noexcept(
        std::is_nothrow_move_constructible_v<T>) {
        std::optional<T>& slot = buffer_[head_];
        out.emplace(std::move(*slot));
        slot.reset();
        head_ = (head_ + 1) % capacity_;
        --size_;
    }

    const std::size_t capacity_;
    mutable std::mutex mu_;
    std::vector<std::optional<T>> buffer_;
    std::size_t head_ = 0;
    std::size_t size_ = 0;
    WaiterQueue<SendAwaiter> send_waiters_;
    WaiterQueue<ReceiveAwaiter> recv_waiters_;
    bool closed_ = false;
};

}  // namespace te::coro
