#include "gateway/order/drop_copy_tap.h"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <deque>
#include <gtest/gtest.h>
#include <stdexcept>
#include <string>
#include <unistd.h>
#include <utility>
#include <variant>
#include <vector>

#include "event_bus/shm_channel.h"
#include "event_bus/shm_journal.h"
#include "omsledger/clearing/ledger_records.h"

namespace {

using namespace gateway::order;

class MemoryReportChannel final {
 public:
  explicit MemoryReportChannel(
      const std::vector<trading::MatchEvent>& events)
      : events_(events.begin(), events.end()) {}

  bool TryPop(trading::MatchEvent& event) {
    if (events_.empty()) {
      return false;
    }
    event = events_.front();
    events_.pop_front();
    return true;
  }

  [[nodiscard]] std::size_t remaining() const noexcept {
    return events_.size();
  }

 private:
  std::deque<trading::MatchEvent> events_;
};

std::string UniqueJournalName() {
  static std::atomic<std::uint32_t> next{0};
  return "/tradeengine_f53_" + std::to_string(::getpid()) + "_" +
         std::to_string(next.fetch_add(1));
}

trading::MatchEvent MakeAck() {
  return trading::OrderAckEvent{
      .req_id = 11,
      .order_id = 21,
      .account_id = 31,
      .symbol_id = 5,
      .side = trading::Side::kBuy,
      .order_type = trading::OrderType::kLimit,
      .price = 10'200,
      .qty = 100,
      .timestamp_ns = 1'000,
      .meta =
          trading::TraceAndOrderMeta{
              .seq_no = 1,
              .ts_ingress_ns = 900,
          },
  };
}

trading::TradeEvent MakeTrade() {
  return trading::TradeEvent{
      .trade_id = 41,
      .symbol_id = 5,
      .aggressor_side = trading::Side::kBuy,
      .exec_price = 10'200,
      .exec_qty = 50,
      .maker_order_id = 20,
      .maker_account_id = 32,
      .maker_leaves_qty = 50,
      .taker_order_id = 21,
      .taker_account_id = 31,
      .taker_leaves_qty = 50,
      .timestamp_ns = 2'000,
      .meta =
          trading::TraceAndOrderMeta{
              .seq_no = 2,
              .ts_match_ns = 1'900,
          },
  };
}

trading::MatchEvent MakeCanceled() {
  return trading::OrderCanceledEvent{
      .req_id = 12,
      .order_id = 21,
      .account_id = 31,
      .symbol_id = 5,
      .side = trading::Side::kBuy,
      .canceled_qty = 50,
      .timestamp_ns = 3'000,
      .meta =
          trading::TraceAndOrderMeta{
              .seq_no = 3,
          },
  };
}

trading::MatchEvent MakeRejected() {
  return trading::OrderRejectedEvent{
      .req_id = 13,
      .order_id = 22,
      .account_id = 31,
      .symbol_id = 5,
      .side = trading::Side::kSell,
      .reason = trading::RejectReason::kRateLimited,
      .cmd_type = trading::CmdType::kNewOrder,
      .price = 10'300,
      .qty = 100,
      .timestamp_ns = 4'000,
      .meta =
          trading::TraceAndOrderMeta{
              .seq_no = 4,
          },
  };
}

TEST(DropCopyTapTest, RetainsRecordSequenceAndPayloadUnderSinkBackpressure) {
  MemoryReportChannel channel(
      std::vector<trading::MatchEvent>{MakeAck(), MakeTrade()});
  std::vector<DropCopyRecord> audit;
  int failures_remaining = 1;
  DropCopyTap tap(
      channel,
      [&audit, &failures_remaining](const DropCopyRecord& record) {
        if (failures_remaining-- > 0) {
          return false;
        }
        audit.push_back(record);
        return true;
      });

  EXPECT_EQ(tap.PollOne(), DropCopyPollStatus::kBackpressured);
  EXPECT_TRUE(tap.has_pending_record());
  EXPECT_EQ(tap.delivered_sequence(), 0U);
  EXPECT_EQ(channel.remaining(), 1U);

  EXPECT_EQ(tap.PollOne(), DropCopyPollStatus::kDelivered);
  ASSERT_EQ(audit.size(), 1U);
  EXPECT_EQ(audit.front().sequence, 1U);
  EXPECT_TRUE(
      std::holds_alternative<trading::OrderAckEvent>(audit.front().event));
  EXPECT_FALSE(tap.has_pending_record());
  EXPECT_EQ(tap.delivered_sequence(), 1U);

  EXPECT_EQ(tap.Drain(1), 1U);
  ASSERT_EQ(audit.size(), 2U);
  EXPECT_EQ(audit[1].sequence, 2U);
  EXPECT_TRUE(
      std::holds_alternative<trading::TradeEvent>(audit[1].event));
  EXPECT_EQ(tap.PollOne(), DropCopyPollStatus::kEmpty);
}

TEST(DropCopyTapTest, CopiesCompleteEventsFromIndependentShmCursor) {
  const std::string journal_name = UniqueJournalName();
  const auto layout = event_bus::ShmJournalLayout::Create(
      event_bus::kShmSlotSize<trading::MatchEvent>, 8);
  ASSERT_TRUE(layout.has_value());
  auto journal =
      event_bus::ShmJournal::Create(journal_name, *layout);
  ASSERT_NE(journal, nullptr);

  event_bus::ShmPublisher<trading::MatchEvent> publisher(*journal);
  event_bus::ShmSubscriber<trading::MatchEvent> oms_subscriber(*journal);
  event_bus::ShmSubscriber<trading::MatchEvent> drop_copy_subscriber(*journal);
  ASSERT_TRUE(publisher.valid());
  ASSERT_TRUE(oms_subscriber.valid());
  ASSERT_TRUE(drop_copy_subscriber.valid());

  const std::vector<trading::MatchEvent> expected{
      MakeAck(),
      MakeTrade(),
      MakeCanceled(),
      MakeRejected(),
  };
  for (const trading::MatchEvent& event : expected) {
    ASSERT_TRUE(publisher.TryPush(event));
  }

  std::vector<trading::MatchEvent> oms_stream;
  trading::MatchEvent event;
  while (oms_subscriber.TryPop(event)) {
    oms_stream.push_back(event);
  }
  ASSERT_EQ(oms_stream.size(), expected.size());

  std::vector<DropCopyRecord> audit_stream;
  DropCopyTap tap(
      drop_copy_subscriber,
      [&audit_stream](const DropCopyRecord& record) {
        audit_stream.push_back(record);
        return true;
      });
  EXPECT_EQ(tap.Drain(10), expected.size());
  ASSERT_EQ(audit_stream.size(), expected.size());

  for (std::size_t index = 0; index < expected.size(); ++index) {
    EXPECT_EQ(audit_stream[index].sequence, index + 1);
    EXPECT_EQ(
        std::memcmp(
            &audit_stream[index].event, &oms_stream[index],
            sizeof(trading::MatchEvent)),
        0);
  }

  const auto& copied_trade =
      std::get<trading::TradeEvent>(audit_stream[1].event);
  const oms::TradeRecord ledger_trade{
      .trade_id = copied_trade.trade_id,
      .symbol_id = copied_trade.symbol_id,
      .maker_order_id = copied_trade.maker_order_id,
      .maker_account_id = copied_trade.maker_account_id,
      .taker_order_id = copied_trade.taker_order_id,
      .taker_account_id = copied_trade.taker_account_id,
      .buyer_account_id = copied_trade.BuyerAccountId(),
      .seller_account_id = copied_trade.SellerAccountId(),
      .exec_price = copied_trade.exec_price,
      .exec_qty = copied_trade.exec_qty,
      .maker_fee = 3,
      .taker_fee = 7,
      .timestamp_ns = copied_trade.timestamp_ns,
  };
  EXPECT_EQ(copied_trade.trade_id, ledger_trade.trade_id);
  EXPECT_EQ(copied_trade.symbol_id, ledger_trade.symbol_id);
  EXPECT_EQ(copied_trade.maker_order_id, ledger_trade.maker_order_id);
  EXPECT_EQ(copied_trade.maker_account_id, ledger_trade.maker_account_id);
  EXPECT_EQ(copied_trade.taker_order_id, ledger_trade.taker_order_id);
  EXPECT_EQ(copied_trade.taker_account_id, ledger_trade.taker_account_id);
  EXPECT_EQ(copied_trade.BuyerAccountId(), ledger_trade.buyer_account_id);
  EXPECT_EQ(copied_trade.SellerAccountId(), ledger_trade.seller_account_id);
  EXPECT_EQ(copied_trade.exec_price, ledger_trade.exec_price);
  EXPECT_EQ(copied_trade.exec_qty, ledger_trade.exec_qty);
  EXPECT_EQ(copied_trade.timestamp_ns, ledger_trade.timestamp_ns);

  static_cast<void>(event_bus::ShmJournal::Unlink(journal_name));
}

TEST(DropCopyTapTest, ReportsSharedMemoryOverrunInsteadOfLookingEmpty) {
  const std::string journal_name = UniqueJournalName();
  const auto layout = event_bus::ShmJournalLayout::Create(
      event_bus::kShmSlotSize<trading::MatchEvent>, 1);
  ASSERT_TRUE(layout.has_value());
  auto journal =
      event_bus::ShmJournal::Create(journal_name, *layout);
  ASSERT_NE(journal, nullptr);
  event_bus::ShmPublisher<trading::MatchEvent> publisher(*journal);
  event_bus::ShmSubscriber<trading::MatchEvent> subscriber(*journal);
  ASSERT_TRUE(publisher.TryPush(MakeAck()));
  ASSERT_TRUE(publisher.TryPush(MakeTrade()));

  std::vector<DropCopyRecord> audit;
  DropCopyTap tap(
      subscriber,
      [&audit](const DropCopyRecord& record) {
        audit.push_back(record);
        return true;
      });
  EXPECT_EQ(tap.PollOne(), DropCopyPollStatus::kSourceOverrun);
  EXPECT_TRUE(audit.empty());
  EXPECT_EQ(tap.delivered_sequence(), 0U);

  EXPECT_EQ(tap.PollOne(), DropCopyPollStatus::kDelivered);
  ASSERT_EQ(audit.size(), 1U);
  EXPECT_EQ(audit.front().sequence, 1U);
  EXPECT_TRUE(
      std::holds_alternative<trading::TradeEvent>(audit.front().event));

  static_cast<void>(event_bus::ShmJournal::Unlink(journal_name));
}

TEST(DropCopyTapTest, RejectsMissingSourceOrSink) {
  EXPECT_THROW(
      DropCopyTap(
          DropCopyTap::ReportPoller{},
          [](const DropCopyRecord&) { return true; }),
      std::invalid_argument);
  EXPECT_THROW(
      DropCopyTap(
          [](trading::MatchEvent&) {
            return DropCopySourceStatus::kEmpty;
          },
          DropCopySink{}),
      std::invalid_argument);
}

}  // namespace
