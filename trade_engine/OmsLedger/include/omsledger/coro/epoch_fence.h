#pragma once

#include <atomic>
#include <cstdint>
#include <variant>

#include "trading_common/events.h"

namespace omsledger::coro {

// 下游防脑裂 Fencing Token 过滤器：丢弃所有 term_epoch < max_seen_epoch 的陈旧报文。
class EpochFence final {
 public:
  explicit EpochFence(std::uint64_t initial_epoch = 0) noexcept
      : max_seen_epoch_(initial_epoch) {}

  EpochFence(const EpochFence&) = delete;
  EpochFence& operator=(const EpochFence&) = delete;

  // 校验并尝试推进 max_seen_epoch；陈旧 epoch 返回 false 并计入丢弃数。
  [[nodiscard]] bool AcceptEpoch(std::uint64_t term_epoch) noexcept {
    std::uint64_t seen = max_seen_epoch_.load(std::memory_order_acquire);
    while (true) {
      if (term_epoch < seen) {
        dropped_count_.fetch_add(1, std::memory_order_relaxed);
        return false;
      }
      if (term_epoch == seen) {
        accepted_count_.fetch_add(1, std::memory_order_relaxed);
        return true;
      }
      if (max_seen_epoch_.compare_exchange_weak(
              seen, term_epoch, std::memory_order_acq_rel,
              std::memory_order_acquire)) {
        accepted_count_.fetch_add(1, std::memory_order_relaxed);
        return true;
      }
    }
  }

  // 过滤全链路 TraceAndOrderMeta。
  [[nodiscard]] bool Accept(const trading::TraceAndOrderMeta& meta) noexcept {
    return AcceptEpoch(meta.term_epoch);
  }

  // 过滤 OmsLedger 入口的 MatchEvent。
  [[nodiscard]] bool Accept(const trading::MatchEvent& event) noexcept {
    const std::uint64_t epoch = std::visit(
        [](const auto& item) -> std::uint64_t {
          return item.meta.term_epoch;
        },
        event);
    return AcceptEpoch(epoch);
  }

  // 过滤 FeedHub 入口的 MarketFeedFrame。
  [[nodiscard]] bool Accept(const trading::MarketFeedFrame& frame) noexcept {
    return AcceptEpoch(frame.meta.term_epoch);
  }

  // 由控制面单调抬高最低可接受 epoch 下限。
  void AdvanceFloor(std::uint64_t min_epoch) noexcept {
    std::uint64_t seen = max_seen_epoch_.load(std::memory_order_acquire);
    while (seen < min_epoch &&
           !max_seen_epoch_.compare_exchange_weak(
               seen, min_epoch, std::memory_order_acq_rel,
               std::memory_order_acquire)) {
    }
  }

  // 重置过滤器状态（仅用于测试或离线重启初始化）。
  void Reset(std::uint64_t initial_epoch = 0) noexcept {
    max_seen_epoch_.store(initial_epoch, std::memory_order_release);
    accepted_count_.store(0, std::memory_order_release);
    dropped_count_.store(0, std::memory_order_release);
  }

  [[nodiscard]] std::uint64_t max_seen_epoch() const noexcept {
    return max_seen_epoch_.load(std::memory_order_acquire);
  }

  [[nodiscard]] std::uint64_t accepted_count() const noexcept {
    return accepted_count_.load(std::memory_order_acquire);
  }

  [[nodiscard]] std::uint64_t dropped_count() const noexcept {
    return dropped_count_.load(std::memory_order_acquire);
  }

 private:
  std::atomic<std::uint64_t> max_seen_epoch_{0};
  std::atomic<std::uint64_t> accepted_count_{0};
  std::atomic<std::uint64_t> dropped_count_{0};
};

}  // namespace omsledger::coro
