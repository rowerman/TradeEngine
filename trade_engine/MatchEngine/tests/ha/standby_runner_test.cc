#include "matchcore/ha/standby_runner.h"

#include <atomic>
#include <cstdint>
#include <gtest/gtest.h>
#include <variant>
#include <vector>

#include "matchcore/engine/sequencer.h"

namespace matchcore::ha {
namespace {

constexpr trading::SymbolId kSymbol = 600519;
constexpr std::size_t kOrderCapacity = 262'144;
constexpr std::size_t kInputCapacity = 1024;
constexpr std::size_t kOutputCapacity = 4096;
constexpr std::size_t kTotalCommands = 200'000;

trading::OrderCommand MakeOrderCommand(std::uint64_t index) {
  trading::OrderCommand cmd;
  cmd.req_id = index;
  cmd.cmd_type = trading::CmdType::kNewOrder;
  cmd.side = (index % 2 == 0) ? trading::Side::kBuy : trading::Side::kSell;
  cmd.order_type = trading::OrderType::kLimit;
  cmd.symbol_id = kSymbol;
  cmd.order_id = index;
  cmd.account_id = 1000 + (index % 16);
  // 交替产生挂单与成交，保持订单簿持续有活跃深度。
  const bool crossing = (index % 5 == 0);
  if (cmd.side == trading::Side::kBuy) {
    cmd.price = crossing ? 10'050 : (9'900 + static_cast<trading::Price>(index % 50));
  } else {
    cmd.price = crossing ? 9'950 : (10'010 + static_cast<trading::Price>(index % 50));
  }
  cmd.qty = static_cast<trading::Qty>(10 + (index % 7));
  cmd.timestamp_ns = 1'700'000'000'000ULL + index;
  return cmd;
}

std::uint64_t ExtractEpoch(const trading::MatchEvent& event) {
  return std::visit(
      [](const auto& item) -> std::uint64_t {
        return item.meta.term_epoch;
      },
      event);
}

std::uint64_t ExtractSeq(const trading::MatchEvent& event) {
  return std::visit(
      [](const auto& item) -> std::uint64_t {
        return item.meta.seq_no;
      },
      event);
}

TEST(StandbyRunnerTest,
     MatchesActiveBitwiseAcross200kOrdersAndTakesOverWithNewEpoch) {
  using Seq = Sequencer<1, kInputCapacity, 1024, 64>;
  using Shard = MatchingShard<kOrderCapacity, kInputCapacity, kOutputCapacity>;
  using Runner = StandbyRunner<kOrderCapacity, kInputCapacity, kOutputCapacity>;

  Seq active_seq;
  Seq standby_seq;
  Shard active_shard(active_seq.ShardQueue(0));
  Shard standby_shard(standby_seq.ShardQueue(0));
  active_shard.RegisterSymbol(kSymbol);
  standby_shard.RegisterSymbol(kSymbol);

  std::atomic<bool> active_is_leader{true};
  std::atomic<std::uint64_t> active_epoch{1};
  std::atomic<bool> standby_is_leader{false};
  std::atomic<std::uint64_t> standby_epoch{1};

  std::size_t active_events = 0;
  std::vector<std::uint64_t> standby_emitted_seqs;
  std::vector<std::uint64_t> standby_emitted_epochs;

  Runner active(
      active_shard,
      EpochAuthority{
          .is_leader = [&] { return active_is_leader.load(); },
          .current_epoch = [&] { return active_epoch.load(); },
      },
      [&](const ShardOutput& out) {
        if (std::holds_alternative<trading::MatchEvent>(out.payload)) {
          ++active_events;
        }
      });
  Runner standby(
      standby_shard,
      EpochAuthority{
          .is_leader = [&] { return standby_is_leader.load(); },
          .current_epoch = [&] { return standby_epoch.load(); },
      },
      [&](const ShardOutput& out) {
        if (const auto* ev =
                std::get_if<trading::MatchEvent>(&out.payload)) {
          standby_emitted_seqs.push_back(ExtractSeq(*ev));
          standby_emitted_epochs.push_back(ExtractEpoch(*ev));
        }
      });

  auto drain_both = [&] {
    while (active_seq.DispatchBatch(256) > 0 ||
           active.ProcessAvailable(256) > 0) {
    }
    while (standby_seq.DispatchBatch(256) > 0 ||
           standby.ProcessAvailable(256) > 0) {
    }
  };

  constexpr std::size_t kFailoverAfter = 100'000;
  for (std::uint64_t i = 1; i <= kTotalCommands; ++i) {
    if (i == kFailoverAfter + 1) {
      // 切换前先清空前 10 万笔指令，模拟精确的故障切换定序边界。
      drain_both();
      EXPECT_EQ(standby.gate().emitted_count(), 0U);
      EXPECT_GT(standby.gate().suppressed_count(), 0U);
      active_is_leader.store(false);
      standby_epoch.store(2);
      standby_is_leader.store(true);
    }

    const trading::OrderCommand cmd = MakeOrderCommand(i);
    while (!active_seq.Submit(cmd)) {
      drain_both();
    }
    while (!standby_seq.Submit(cmd)) {
      drain_both();
    }
    if (i % 128 == 0 || i == kTotalCommands) {
      drain_both();
    }
  }
  drain_both();

  EXPECT_EQ(active_shard.processed_count(), kTotalCommands);
  EXPECT_EQ(standby_shard.processed_count(), kTotalCommands);
  EXPECT_GT(active_events, 0U);

  // 接管后备机只输出 seq >= kFailoverAfter + 1 且全部盖上 epoch = 2。
  ASSERT_FALSE(standby_emitted_seqs.empty());
  EXPECT_EQ(standby.gate().takeover_count(), 1U);
  EXPECT_EQ(standby.gate().takeover_start_seq(), kFailoverAfter + 1);
  EXPECT_EQ(standby.active_epoch(), 2U);
  for (std::size_t idx = 0; idx < standby_emitted_seqs.size(); ++idx) {
    EXPECT_GE(standby_emitted_seqs[idx], kFailoverAfter + 1);
    EXPECT_EQ(standby_emitted_epochs[idx], 2U);
  }

  // 20 万笔指令后对比双机完整订单簿快照，必须 100% 比特级一致。
  const auto active_snapshot = active.CaptureBookSnapshot(kSymbol);
  const auto standby_snapshot = standby.CaptureBookSnapshot(kSymbol);
  ASSERT_FALSE(active_snapshot.empty());
  EXPECT_EQ(active_snapshot.size(), standby_snapshot.size());
  EXPECT_EQ(ComputeSnapshotDigest(active_snapshot),
            ComputeSnapshotDigest(standby_snapshot));
  EXPECT_TRUE(CompareOrderSnapshotsBitwise(active_snapshot, standby_snapshot));
}

}  // namespace
}  // namespace matchcore::ha
