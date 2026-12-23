#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include "matchcore/engine/matching_shard.h"
#include "matchcore/engine/sequencer.h"
#include "matchcore/persist/kv_snapshot_store.h"
#include "matchcore/persist/recovery_loader.h"

namespace matchcore {
namespace {

class MemoryKvClient final : public SnapshotKvClient {
 public:
  SnapshotKvGetStatus Get(std::string_view key,
                          std::string* value) override {
    const auto iterator = values.find(std::string(key));
    if (iterator == values.end()) {
      return SnapshotKvGetStatus::kNotFound;
    }
    *value = iterator->second;
    return SnapshotKvGetStatus::kOk;
  }

  bool Apply(std::span<const SnapshotKvMutation> mutations) override {
    if (fail_apply) {
      return false;
    }
    for (const SnapshotKvMutation& mutation : mutations) {
      if (mutation.type == SnapshotKvMutationType::kPut) {
        values[mutation.key] = mutation.value;
      } else {
        values.erase(mutation.key);
      }
    }
    return true;
  }

  bool Scan(std::string_view start_key, std::string_view end_key,
            std::vector<SnapshotKvEntry>* entries) override {
    entries->clear();
    for (auto iterator = values.lower_bound(std::string(start_key));
         iterator != values.end() &&
         (end_key.empty() || iterator->first < end_key);
         ++iterator) {
      entries->push_back({iterator->first, iterator->second});
    }
    return true;
  }

  std::size_t CountPrefix(std::string_view prefix) const {
    return static_cast<std::size_t>(std::count_if(
        values.begin(), values.end(), [prefix](const auto& item) {
          return item.first.starts_with(prefix);
        }));
  }

  std::map<std::string, std::string> values;
  bool fail_apply{false};
};

class FileBackedKvClient final : public SnapshotKvClient {
 public:
  explicit FileBackedKvClient(std::filesystem::path path)
      : path_(std::move(path)) {
    Load();
    if (valid_) {
      log_.open(path_, std::ios::binary | std::ios::app);
      valid_ = log_.is_open();
    }
  }

  ~FileBackedKvClient() override = default;

  SnapshotKvGetStatus Get(std::string_view key,
                          std::string* value) override {
    if (!valid_) {
      return SnapshotKvGetStatus::kError;
    }
    const auto iterator = values_.find(std::string(key));
    if (iterator == values_.end()) {
      return SnapshotKvGetStatus::kNotFound;
    }
    *value = iterator->second;
    return SnapshotKvGetStatus::kOk;
  }

  bool Apply(std::span<const SnapshotKvMutation> mutations) override {
    if (!valid_) {
      return false;
    }
    for (const SnapshotKvMutation& mutation : mutations) {
      if (mutation.key.empty()) {
        return false;
      }
      WriteU64(log_, mutation.key.size());
      WriteU64(log_, mutation.value.size());
      log_.write(mutation.key.data(),
                 static_cast<std::streamsize>(mutation.key.size()));
      log_.write(mutation.value.data(),
                 static_cast<std::streamsize>(mutation.value.size()));
    }
    log_.flush();
    if (!log_) {
      valid_ = false;
      return false;
    }
    for (const SnapshotKvMutation& mutation : mutations) {
      if (mutation.type == SnapshotKvMutationType::kPut) {
        values_[mutation.key] = mutation.value;
      } else {
        values_.erase(mutation.key);
      }
    }
    return true;
  }

  bool Scan(std::string_view start_key, std::string_view end_key,
            std::vector<SnapshotKvEntry>* entries) override {
    if (!valid_) {
      return false;
    }
    entries->clear();
    for (auto iterator = values_.lower_bound(std::string(start_key));
         iterator != values_.end() &&
         (end_key.empty() || iterator->first < end_key);
         ++iterator) {
      entries->push_back({iterator->first, iterator->second});
    }
    return true;
  }

  [[nodiscard]] bool valid() const noexcept {
    return valid_;
  }

 private:
  static void WriteU64(std::ostream& output, std::uint64_t value) {
    std::array<char, 8> bytes{};
    for (std::size_t index = 0; index < bytes.size(); ++index) {
      bytes[index] =
          static_cast<char>((value >> ((7 - index) * 8)) & 0xffU);
    }
    output.write(bytes.data(),
                 static_cast<std::streamsize>(bytes.size()));
  }

  static bool ReadU64(std::istream& input, std::uint64_t* value) {
    std::array<char, 8> bytes{};
    input.read(bytes.data(),
               static_cast<std::streamsize>(bytes.size()));
    if (!input) {
      return false;
    }
    std::uint64_t decoded = 0;
    for (const char byte : bytes) {
      decoded = (decoded << 8) |
                static_cast<unsigned char>(byte);
    }
    *value = decoded;
    return true;
  }

  void Load() {
    if (!std::filesystem::exists(path_)) {
      return;
    }
    std::ifstream input(path_, std::ios::binary);
    if (!input.is_open()) {
      valid_ = false;
      return;
    }
    while (input.peek() != std::char_traits<char>::eof()) {
      std::uint64_t key_size = 0;
      std::uint64_t value_size = 0;
      if (!ReadU64(input, &key_size) ||
          !ReadU64(input, &value_size) ||
          key_size > (1U << 24U) ||
          value_size > (1U << 24U)) {
        valid_ = false;
        return;
      }
      std::string key(static_cast<std::size_t>(key_size), '\0');
      std::string value(static_cast<std::size_t>(value_size), '\0');
      input.read(key.data(), static_cast<std::streamsize>(key.size()));
      input.read(value.data(),
                 static_cast<std::streamsize>(value.size()));
      if (!input) {
        valid_ = false;
        return;
      }
      if (value.empty()) {
        values_.erase(key);
      } else {
        values_[key] = std::move(value);
      }
    }
  }

  std::filesystem::path path_;
  std::map<std::string, std::string> values_;
  std::ofstream log_;
  bool valid_{true};
};

class TempDirectory {
 public:
  TempDirectory() {
    std::string pattern = "/tmp/matchcore-recovery-XXXXXX";
    if (::mkdtemp(pattern.data()) != nullptr) {
      path_ = std::move(pattern);
    }
  }

  ~TempDirectory() {
    if (!path_.empty()) {
      std::error_code error;
      std::filesystem::remove_all(path_, error);
    }
  }

  [[nodiscard]] const std::filesystem::path& path() const noexcept {
    return path_;
  }

 private:
  std::filesystem::path path_;
};

OrderSnapshot MakeSnapshotOrder(trading::SeqNum seq_num,
                                trading::OrderId order_id,
                                trading::Side side,
                                trading::Price price,
                                trading::Qty qty) {
  return {
      .seq_num = seq_num,
      .order_id = order_id,
      .account_id = 1000 + order_id,
      .price = price,
      .leaves_qty = qty,
      .side = side,
  };
}

trading::OrderCommand MakeNewOrder(trading::SymbolId symbol_id,
                                   trading::OrderId order_id,
                                   trading::Side side,
                                   trading::Price price,
                                   trading::Qty qty) {
  return {
      .req_id = order_id,
      .cmd_type = trading::CmdType::kNewOrder,
      .side = side,
      .order_type = trading::OrderType::kLimit,
      .symbol_id = symbol_id,
      .order_id = order_id,
      .account_id = 1000 + order_id,
      .price = price,
      .qty = qty,
      .timestamp_ns = 0,
  };
}

trading::OrderCommand MakeCancel(trading::SymbolId symbol_id,
                                 trading::OrderId order_id) {
  return {
      .req_id = order_id + 100'000,
      .cmd_type = trading::CmdType::kCancelOrder,
      .side = trading::Side::kBuy,
      .order_type = trading::OrderType::kLimit,
      .symbol_id = symbol_id,
      .order_id = order_id,
      .account_id = 1000 + order_id,
      .price = 0,
      .qty = 0,
      .timestamp_ns = 0,
  };
}

std::span<const std::byte> Bytes(const trading::OrderCommand& command) {
  return std::as_bytes(std::span(&command, 1));
}

std::vector<std::tuple<trading::SeqNum, trading::OrderId,
                       trading::AccountId, trading::Price, trading::Qty,
                       trading::Side>>
CollectOrders(const auto& book) {
  std::vector<std::tuple<trading::SeqNum, trading::OrderId,
                         trading::AccountId, trading::Price,
                         trading::Qty, trading::Side>>
      orders;
  book.ForEachActiveOrderBySequence(
      [&orders](const OrderNode& order) {
        orders.emplace_back(order.seq_num, order.order_id,
                            order.account_id, order.price,
                            order.leaves_qty, order.side);
      });
  return orders;
}

TEST(RecoveryLoaderTest, RestoresSnapshotThenReplaysWalChanges) {
  constexpr trading::SymbolId kSymbol = 7;
  MemoryKvClient client;
  KvSnapshotStore store(client);
  const std::vector<OrderSnapshot> snapshot_orders{
      MakeSnapshotOrder(1, 11, trading::Side::kBuy, 100, 10),
      MakeSnapshotOrder(2, 12, trading::Side::kBuy, 100, 7),
      MakeSnapshotOrder(3, 13, trading::Side::kSell, 110, 5),
  };
  ASSERT_TRUE(store.SaveSnapshot(kSymbol, 1, 10, 4,
                                 snapshot_orders));

  const trading::OrderCommand cancel_a = MakeCancel(kSymbol, 11);
  const trading::OrderCommand add_d =
      MakeNewOrder(kSymbol, 14, trading::Side::kBuy, 99, 4);
  const trading::OrderCommand add_e =
      MakeNewOrder(kSymbol, 15, trading::Side::kBuy, 100, 3);
  ASSERT_TRUE(store.AppendJournal(kSymbol, 11, Bytes(cancel_a)));
  ASSERT_TRUE(store.AppendJournal(kSymbol, 12, Bytes(add_d)));
  ASSERT_TRUE(store.AppendJournal(kSymbol, 13, Bytes(add_e)));

  RecoveryLoader<64>::Result result;
  ASSERT_TRUE(RecoveryLoader<64>(store).Load(kSymbol, &result));
  ASSERT_NE(result.book, nullptr);
  EXPECT_EQ(result.last_seq_num, 13U);
  EXPECT_EQ(result.metadata.last_seq_num, 13U);
  EXPECT_EQ(result.metadata.latest_snap_id, 1U);
  EXPECT_EQ(result.metadata.best_bid, 100);
  EXPECT_EQ(result.metadata.best_ask, 110);
  EXPECT_EQ(result.book->ActiveOrderCount(), 4U);
  EXPECT_FALSE(result.book->ContainsOrder(11));
  ASSERT_TRUE(result.book->ContainsOrder(12));
  ASSERT_TRUE(result.book->ContainsOrder(13));
  ASSERT_TRUE(result.book->ContainsOrder(14));
  ASSERT_TRUE(result.book->ContainsOrder(15));
  EXPECT_EQ(result.book->LevelQuantity(trading::Side::kBuy, 100), 10);
  EXPECT_EQ(result.book->LevelQuantity(trading::Side::kBuy, 99), 4);

  ASSERT_EQ(result.initial_frames.size(), 5U);
  EXPECT_EQ(result.initial_frames.front().frame_type,
            trading::MarketFeedFrameType::kSnapshotBegin);
  EXPECT_EQ(result.initial_frames.back().frame_type,
            trading::MarketFeedFrameType::kSnapshotEnd);
  for (trading::SeqNum index = 0;
       index < result.initial_frames.size(); ++index) {
    const trading::MarketFeedFrame& frame =
        result.initial_frames[index];
    EXPECT_EQ(frame.feed_seq_num, 5 + index);
    EXPECT_EQ(frame.snapshot_id, 1U);
    EXPECT_EQ(frame.flags, trading::kMarketFeedFlagSnapshot);
  }
  EXPECT_EQ(result.initial_frames[1].price, 100);
  EXPECT_EQ(result.initial_frames[1].qty, 10);
  EXPECT_EQ(result.initial_frames[2].price, 99);
  EXPECT_EQ(result.initial_frames[3].side, trading::Side::kSell);
  EXPECT_EQ(result.next_feed_seq_num, 10U);
}

TEST(RecoveryLoaderTest, AsyncWriterSnapshotsAndRecoversAfterWalReplay) {
  constexpr trading::SymbolId kSymbol = 7;
  MemoryKvClient client;
  KvSnapshotStore store(client);
  AsyncSnapshotWriter writer(store);
  std::jthread writer_thread(
      [&writer](std::stop_token stop) { writer.Run(stop, 64); });

  Sequencer<1, 64, 64> sequencer;
  MatchingShard<50'000, 64, 256> shard(sequencer.ShardQueue(0));
  shard.RegisterSymbol(kSymbol);
  shard.EnablePersistence(writer, 5, [] { return 40U; });

  const std::vector<trading::OrderCommand> commands{
      MakeNewOrder(kSymbol, 21, trading::Side::kBuy, 100, 5),
      MakeNewOrder(kSymbol, 22, trading::Side::kBuy, 100, 4),
      MakeNewOrder(kSymbol, 23, trading::Side::kSell, 110, 2),
      MakeCancel(kSymbol, 21),
      MakeNewOrder(kSymbol, 24, trading::Side::kBuy, 99, 3),
      MakeCancel(kSymbol, 22),
      MakeNewOrder(kSymbol, 25, trading::Side::kBuy, 100, 6),
      MakeNewOrder(kSymbol, 26, trading::Side::kBuy, 101, 2),
      MakeCancel(kSymbol, 24),
      MakeNewOrder(kSymbol, 27, trading::Side::kBuy, 98, 3),
      MakeCancel(kSymbol, 25),
  };

  ShardOutput output;
  for (const trading::OrderCommand& command : commands) {
    ASSERT_TRUE(sequencer.Submit(command));
    ASSERT_EQ(sequencer.DispatchBatch(1), 1U);
    ASSERT_TRUE(shard.ProcessOne());
    while (shard.TryPopOutput(output)) {
    }
  }
  writer_thread.request_stop();
  writer_thread.join();

  EXPECT_FALSE(writer.failed());
  EXPECT_EQ(writer.journal_count(), commands.size());
  EXPECT_EQ(writer.snapshot_count(), 2U);
  EXPECT_EQ(shard.latest_snapshot_id(kSymbol), 2U);
  EXPECT_EQ(client.CountPrefix("mc/snap/7/000000000001/ord/"), 0U);

  const std::vector<std::tuple<trading::SeqNum, trading::OrderId,
                               trading::AccountId, trading::Price,
                               trading::Qty, trading::Side>>
      original_orders = CollectOrders(*shard.FindBook(kSymbol));
  RecoveryLoader<50'000>::Result recovered;
  ASSERT_TRUE(
      RecoveryLoader<50'000>(store).Load(kSymbol, &recovered));
  ASSERT_NE(recovered.book, nullptr);
  EXPECT_EQ(CollectOrders(*recovered.book), original_orders);
  EXPECT_EQ(recovered.metadata.latest_snap_id, 2U);
  EXPECT_EQ(recovered.last_seq_num, 11U);

  Sequencer<1, 8, 8> restored_sequencer;
  MatchingShard<50'000, 8, 16> restored_shard(
      restored_sequencer.ShardQueue(0));
  restored_shard.RestoreBook(kSymbol, std::move(recovered.book),
                             recovered.metadata.latest_snap_id,
                             recovered.last_seq_num);
  ASSERT_NE(restored_shard.FindBook(kSymbol), nullptr);
  EXPECT_EQ(restored_shard.FindBook(kSymbol)->ActiveOrderCount(),
            original_orders.size());
  EXPECT_EQ(restored_shard.latest_snapshot_id(kSymbol), 2U);
  EXPECT_EQ(restored_shard.last_seq_num(), 11U);
}

TEST(RecoveryLoaderTest, SurvivesKillNineAfterTwoSnapshots) {
  constexpr trading::SymbolId kSymbol = 7;
  constexpr std::uint64_t kCommandCount = 50'000;
  constexpr std::size_t kSnapshotInterval = 18'000;
  TempDirectory temp_directory;
  ASSERT_FALSE(temp_directory.path().empty());
  const std::filesystem::path kv_path =
      temp_directory.path() / "kv.log";

  std::array<int, 2> pipe_fds{};
  ASSERT_EQ(::pipe(pipe_fds.data()), 0);
  const pid_t child = ::fork();
  ASSERT_NE(child, -1);
  if (child == 0) {
    ::close(pipe_fds[0]);
    FileBackedKvClient client(kv_path);
    if (!client.valid()) {
      ::_exit(1);
    }
    KvSnapshotStore store(client);
    AsyncSnapshotWriter writer(store);
    std::jthread writer_thread(
        [&writer](std::stop_token stop) { writer.Run(stop, 256); });

    Sequencer<1, 64, 64> sequencer;
    MatchingShard<50'000, 64, 256> shard(sequencer.ShardQueue(0));
    shard.RegisterSymbol(kSymbol);
    shard.EnablePersistence(writer, kSnapshotInterval,
                            [] { return 77U; });

    ShardOutput output;
    for (std::uint64_t index = 1; index <= kCommandCount; ++index) {
      const trading::OrderCommand command =
          MakeNewOrder(kSymbol, index, trading::Side::kBuy, 100, 1);
      while (!sequencer.Submit(command)) {
        std::this_thread::yield();
      }
      if (sequencer.DispatchBatch(1) != 1 || !shard.ProcessOne()) {
        ::_exit(2);
      }
      while (shard.TryPopOutput(output)) {
      }
    }

    while (!writer.failed() &&
           (writer.journal_count() < kCommandCount ||
            writer.snapshot_count() < 2)) {
      std::this_thread::yield();
    }
    if (writer.failed()) {
      ::_exit(3);
    }
    if (::write(pipe_fds[1], "R", 1) != 1) {
      ::_exit(4);
    }
    for (;;) {
      ::pause();
    }
  }

  ::close(pipe_fds[1]);
  pollfd ready{
      .fd = pipe_fds[0],
      .events = POLLIN,
      .revents = 0,
  };
  const int poll_result = ::poll(&ready, 1, 30'000);
  char signal_byte = '\0';
  const bool child_ready =
      poll_result == 1 &&
      ::read(pipe_fds[0], &signal_byte, 1) == 1 &&
      signal_byte == 'R';
  ::close(pipe_fds[0]);
  ASSERT_TRUE(child_ready);
  ASSERT_EQ(::kill(child, SIGKILL), 0);

  int status = 0;
  ASSERT_EQ(::waitpid(child, &status, 0), child);
  ASSERT_TRUE(WIFSIGNALED(status));
  EXPECT_EQ(WTERMSIG(status), SIGKILL);

  FileBackedKvClient recovered_client(kv_path);
  ASSERT_TRUE(recovered_client.valid());
  KvSnapshotStore recovered_store(recovered_client);
  SnapshotMetadata persisted_metadata;
  std::vector<OrderSnapshot> persisted_orders;
  std::vector<JournalEntry> persisted_journal;
  ASSERT_TRUE(recovered_store.LoadLatest(
      kSymbol, &persisted_metadata, &persisted_orders,
      &persisted_journal));
  EXPECT_EQ(persisted_metadata.latest_snap_id, 2U);
  EXPECT_EQ(persisted_metadata.last_seq_num, 36'000U);
  EXPECT_EQ(persisted_orders.size(), 36'000U);
  EXPECT_EQ(persisted_journal.size(), 14'000U);

  RecoveryLoader<50'000>::Result recovered;
  ASSERT_TRUE(
      RecoveryLoader<50'000>(recovered_store)
          .Load(kSymbol, &recovered));
  ASSERT_NE(recovered.book, nullptr);
  EXPECT_EQ(recovered.book->ActiveOrderCount(), kCommandCount);
  EXPECT_EQ(recovered.last_seq_num, kCommandCount);
  EXPECT_EQ(recovered.book->LevelQuantity(trading::Side::kBuy, 100),
            static_cast<trading::Qty>(kCommandCount));
  ASSERT_EQ(recovered.initial_frames.size(), 3U);
  EXPECT_EQ(recovered.initial_frames.front().feed_seq_num, 78U);
  EXPECT_EQ(recovered.initial_frames.back().feed_seq_num, 80U);
  EXPECT_EQ(recovered.next_feed_seq_num, 81U);
}

TEST(RecoveryLoaderTest, RejectsInvalidInputsAndBackendFailures) {
  MemoryKvClient client;
  KvSnapshotStore store(client);
  AsyncSnapshotWriter writer(store);
  EXPECT_FALSE(writer.PublishJournal(
      8, 1, MakeNewOrder(7, 1, trading::Side::kBuy, 100, 1)));
  EXPECT_FALSE(writer.PublishSnapshot({
      .symbol_id = 7,
      .snap_id = 0,
      .last_seq_num = 1,
      .last_feed_seq_num = 0,
      .orders = {},
  }));

  client.fail_apply = true;
  ASSERT_TRUE(writer.PublishJournal(
      7, 1, MakeNewOrder(7, 1, trading::Side::kBuy, 100, 1)));
  EXPECT_EQ(writer.ProcessAvailable(1), 1U);
  EXPECT_TRUE(writer.failed());
  EXPECT_FALSE(writer.PublishJournal(
      7, 2, MakeNewOrder(7, 2, trading::Side::kBuy, 100, 1)));

  client.fail_apply = false;
  const std::vector<OrderSnapshot> orders{
      MakeSnapshotOrder(1, 11, trading::Side::kBuy, 100, 10),
  };
  ASSERT_TRUE(store.SaveSnapshot(7, 1, 10, 4, orders));
  client.values["mc/wal/7/00000000000000000011"] = "bad";

  RecoveryLoader<64>::Result result;
  result.last_seq_num = 99;
  result.book = std::make_unique<OrderBook<64>>(7);
  EXPECT_FALSE(RecoveryLoader<64>(store).Load(7, &result));
  EXPECT_EQ(result.last_seq_num, 99U);
  ASSERT_NE(result.book, nullptr);
  EXPECT_EQ(result.book->ActiveOrderCount(), 0U);
}

TEST(MatchingShardRecoveryTest, ValidatesRestoreAndPersistenceConfiguration) {
  Sequencer<1, 8, 8> sequencer;
  MatchingShard<64, 8, 16> shard(sequencer.ShardQueue(0));
  MemoryKvClient client;
  KvSnapshotStore store(client);
  AsyncSnapshotWriter writer(store);

  EXPECT_THROW(shard.EnablePersistence(writer, 0),
               std::invalid_argument);
  EXPECT_THROW(
      shard.RestoreBook(7, std::make_unique<OrderBook<64>>(8), 0),
      std::invalid_argument);
}

}  // namespace
}  // namespace matchcore
