#include "matchcore/ha/standby_runner.h"

#include <cstring>
#include <variant>

namespace matchcore::ha {
namespace {

constexpr std::uint64_t kFnvOffsetBasis = 14695981039346656037ULL;
constexpr std::uint64_t kFnvPrime = 1099511628211ULL;

void HashBytes(std::uint64_t* hash, const void* data, std::size_t size) noexcept {
  const auto* bytes = static_cast<const unsigned char*>(data);
  for (std::size_t i = 0; i < size; ++i) {
    *hash ^= static_cast<std::uint64_t>(bytes[i]);
    *hash *= kFnvPrime;
  }
}

void StampMeta(trading::TraceAndOrderMeta& meta,
               std::uint64_t term_epoch,
               trading::SeqNum seq_num) noexcept {
  meta.term_epoch = term_epoch;
  if (meta.seq_no == 0) {
    meta.seq_no = seq_num;
  }
}

}  // namespace

void StampMatchEventEpoch(trading::MatchEvent& event,
                          std::uint64_t term_epoch,
                          trading::SeqNum seq_num) noexcept {
  std::visit(
      [term_epoch, seq_num](auto& item) {
        StampMeta(item.meta, term_epoch, seq_num);
      },
      event);
}

bool CompareOrderSnapshotsBitwise(
    std::span<const OrderSnapshot> lhs,
    std::span<const OrderSnapshot> rhs) noexcept {
  if (lhs.size() != rhs.size()) {
    return false;
  }
  if (lhs.empty()) {
    return true;
  }
  return std::memcmp(lhs.data(), rhs.data(),
                     lhs.size() * sizeof(OrderSnapshot)) == 0;
}

std::uint64_t ComputeSnapshotDigest(
    std::span<const OrderSnapshot> snapshots) noexcept {
  std::uint64_t hash = kFnvOffsetBasis;
  for (const OrderSnapshot& snapshot : snapshots) {
    HashBytes(&hash, &snapshot.seq_num, sizeof(snapshot.seq_num));
    HashBytes(&hash, &snapshot.order_id, sizeof(snapshot.order_id));
    HashBytes(&hash, &snapshot.account_id, sizeof(snapshot.account_id));
    HashBytes(&hash, &snapshot.price, sizeof(snapshot.price));
    HashBytes(&hash, &snapshot.leaves_qty, sizeof(snapshot.leaves_qty));
    HashBytes(&hash, &snapshot.side, sizeof(snapshot.side));
  }
  return hash;
}

StandbyEgressGate::StandbyEgressGate(EpochAuthority authority)
    : authority_(std::move(authority)) {}

bool StandbyEgressGate::ShouldEmit() const noexcept {
  return authority_.is_leader && authority_.is_leader();
}

bool StandbyEgressGate::ProcessOutput(
    ShardOutput output,
    const std::function<void(const ShardOutput&)>& emit) {
  const trading::SeqNum prev_seq =
      last_applied_seq_.load(std::memory_order_acquire);
  const bool is_leader = ShouldEmit();

  if (!is_leader) {
    // 非主状态关闭出盘闸门（Silent Egress），仅推进 last_applied_seq。
    was_leader_ = false;
    if (output.seq_num > prev_seq) {
      last_applied_seq_.store(output.seq_num, std::memory_order_release);
    }
    suppressed_count_.fetch_add(1, std::memory_order_release);
    return false;
  }

  const std::uint64_t epoch =
      authority_.current_epoch ? authority_.current_epoch() : 0U;
  if (!was_leader_) {
    // 刚获选新主：锁定新的 term_epoch，并记录无缝接管起点 last_applied_seq + 1。
    was_leader_ = true;
    active_epoch_.store(epoch, std::memory_order_release);
    takeover_start_seq_.store(prev_seq + 1, std::memory_order_release);
    takeover_count_.fetch_add(1, std::memory_order_release);
  } else if (epoch > active_epoch_.load(std::memory_order_acquire)) {
    active_epoch_.store(epoch, std::memory_order_release);
  }

  const trading::SeqNum start_seq =
      takeover_start_seq_.load(std::memory_order_acquire);
  if (output.seq_num > prev_seq) {
    last_applied_seq_.store(output.seq_num, std::memory_order_release);
  }
  if (output.seq_num < start_seq) {
    suppressed_count_.fetch_add(1, std::memory_order_release);
    return false;
  }

  const std::uint64_t current_epoch =
      active_epoch_.load(std::memory_order_acquire);
  if (auto* match_event =
          std::get_if<trading::MatchEvent>(&output.payload)) {
    StampMatchEventEpoch(*match_event, current_epoch, output.seq_num);
  }
  if (emit) {
    emit(output);
  }
  emitted_count_.fetch_add(1, std::memory_order_release);
  return true;
}

}  // namespace matchcore::ha
