#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include "matchcore/integration/raftkv_snapshot_kv_client.h"
#include "matchcore/persist/kv_snapshot_store.h"
#include "rpc_kv.pb.h"
#include "raftkv/client/kv_client.h"
#include "raftkv/net/event_loop.h"
#include "raftkv/rpc/kv_methods.h"
#include "raftkv/rpc/rpc_server.h"
#include "trading_common/events.h"

namespace matchcore {
namespace {

struct MockStore {
  std::map<std::string, std::string> values;
  std::size_t page_size = 0;
};

raftkv::Status RegisterHandlers(
    raftkv::RpcServer* server,
    const std::shared_ptr<MockStore>& store) {
  raftkv::Status status = server->RegisterMethod(
      raftkv::kKvGetRpcMethod,
      [store](const raftkv::RpcFrame& frame,
              raftkv::RpcReplyCallback done) {
        raftkv::proto::KvGetRequest request;
        if (!request.ParseFromString(frame.payload)) {
          done(raftkv::Status::InvalidArgument("invalid get"), nullptr);
          return;
        }
        raftkv::proto::KvGetResponse response;
        const auto iterator = store->values.find(request.key());
        if (iterator == store->values.end()) {
          response.set_status(raftkv::proto::STATUS_CODE_NOT_FOUND);
        } else {
          response.set_status(raftkv::proto::STATUS_CODE_OK);
          response.set_value(iterator->second);
        }
        done(raftkv::Status::OK(), &response);
      });
  if (!status.ok()) {
    return status;
  }

  status = server->RegisterMethod(
      raftkv::kKvPutRpcMethod,
      [store](const raftkv::RpcFrame& frame,
              raftkv::RpcReplyCallback done) {
        raftkv::proto::KvPutRequest request;
        if (!request.ParseFromString(frame.payload)) {
          done(raftkv::Status::InvalidArgument("invalid put"), nullptr);
          return;
        }
        store->values[request.key()] = request.value();
        raftkv::proto::KvPutResponse response;
        response.set_status(raftkv::proto::STATUS_CODE_OK);
        done(raftkv::Status::OK(), &response);
      });
  if (!status.ok()) {
    return status;
  }

  status = server->RegisterMethod(
      raftkv::kKvDeleteRpcMethod,
      [store](const raftkv::RpcFrame& frame,
              raftkv::RpcReplyCallback done) {
        raftkv::proto::KvDeleteRequest request;
        if (!request.ParseFromString(frame.payload)) {
          done(raftkv::Status::InvalidArgument("invalid delete"), nullptr);
          return;
        }
        store->values.erase(request.key());
        raftkv::proto::KvDeleteResponse response;
        response.set_status(raftkv::proto::STATUS_CODE_OK);
        done(raftkv::Status::OK(), &response);
      });
  if (!status.ok()) {
    return status;
  }

  return server->RegisterMethod(
      raftkv::kKvScanRpcMethod,
      [store](const raftkv::RpcFrame& frame,
              raftkv::RpcReplyCallback done) {
        raftkv::proto::KvScanRequest request;
        if (!request.ParseFromString(frame.payload)) {
          done(raftkv::Status::InvalidArgument("invalid scan"), nullptr);
          return;
        }

        raftkv::proto::KvScanResponse response;
        response.set_status(raftkv::proto::STATUS_CODE_OK);
        auto iterator = store->values.lower_bound(request.start_key());
        std::size_t count = 0;
        const std::size_t page_limit =
            store->page_size == 0
                ? request.limit()
                : std::min<std::size_t>(store->page_size, request.limit());
        while (iterator != store->values.end() &&
               (request.end_key().empty() ||
                iterator->first < request.end_key()) &&
               count < page_limit) {
          raftkv::proto::KvEntry* entry = response.add_entries();
          entry->set_key(iterator->first);
          entry->set_value(iterator->second);
          ++iterator;
          ++count;
        }
        response.set_has_more(
            iterator != store->values.end() &&
            (request.end_key().empty() ||
             iterator->first < request.end_key()));
        done(raftkv::Status::OK(), &response);
      });
}

OrderSnapshot MakeOrder(trading::SeqNum seq_num,
                        trading::OrderId order_id) {
  return {
      .seq_num = seq_num,
      .order_id = order_id,
      .account_id = order_id + 1000,
      .price = 100,
      .leaves_qty = 5,
      .side = trading::Side::kBuy,
  };
}

trading::OrderCommand MakeCommand(trading::OrderId order_id) {
  trading::OrderCommand command;
  command.symbol_id = 7;
  command.order_id = order_id;
  command.account_id = order_id + 1000;
  command.price = 100;
  command.qty = 5;
  return command;
}

TEST(RaftKvSnapshotKvClientTest, DrivesSnapshotStoreThroughKvRpc) {
  raftkv::EventLoop loop;
  raftkv::RpcServer server(&loop, "snapshot-kv-client", 0);
  auto store_values = std::make_shared<MockStore>();
  store_values->page_size = 1;
  ASSERT_TRUE(RegisterHandlers(&server, store_values).ok());
  ASSERT_TRUE(server.Start().ok());

  raftkv::KVClientOptions options;
  options.endpoints.push_back({"127.0.0.1", server.Port()});
  options.request_timeout_ms = 1000;
  options.max_retries = 2;
  std::unique_ptr<raftkv::KVClient> client;
  ASSERT_TRUE(raftkv::KVClient::Create(&loop, options, &client).ok());
  ASSERT_TRUE(client->Start().ok());

  RaftKvSnapshotKvClient adapter(client.get());
  KvSnapshotStore snapshot_store(adapter);
  EXPECT_TRUE(adapter.Apply({}));
  const SnapshotKvMutation empty_key{
      SnapshotKvMutationType::kPut, "", "value"};
  const std::vector<SnapshotKvMutation> invalid_mutations{empty_key};
  EXPECT_FALSE(adapter.Apply(invalid_mutations));
  EXPECT_EQ(adapter.Get("key", nullptr), SnapshotKvGetStatus::kError);
  EXPECT_FALSE(adapter.Scan("a", "z", nullptr));

  struct Summary {
    bool save_first = false;
    bool save_second = false;
    SnapshotKvGetStatus first_meta_status = SnapshotKvGetStatus::kError;
    bool cleanup = false;
    bool load = false;
    SnapshotMetadata metadata;
    std::vector<OrderSnapshot> orders;
    std::vector<JournalEntry> journal;
    bool exception = false;
  } summary;

  std::thread worker([&] {
    try {
      const std::vector<OrderSnapshot> first{
          MakeOrder(1, 11), MakeOrder(2, 12)};
      const std::vector<OrderSnapshot> second{
          MakeOrder(18, 21), MakeOrder(20, 23)};
      summary.save_first =
          snapshot_store.SaveSnapshot(7, 1, 10, 4, first);
      std::string first_meta;
      summary.first_meta_status =
          adapter.Get("mc/snap/7/meta", &first_meta);
      summary.save_second =
          snapshot_store.SaveSnapshot(7, 2, 20, 9, second);
      summary.cleanup = snapshot_store.CleanupOldSnapshot(7, 1);
      const trading::OrderCommand first_command = MakeCommand(31);
      const trading::OrderCommand second_command = MakeCommand(32);
      const bool first_appended = snapshot_store.AppendJournal(
          7, 21, std::as_bytes(std::span(&first_command, 1)));
      const bool second_appended = snapshot_store.AppendJournal(
          7, 22, std::as_bytes(std::span(&second_command, 1)));
      summary.load =
          first_appended && second_appended &&
          snapshot_store.LoadLatest(7, &summary.metadata, &summary.orders,
                                    &summary.journal);
    } catch (...) {
      summary.exception = true;
    }
    loop.Quit();
  });

  loop.Loop();
  worker.join();
  client->Stop();
  server.Stop();

  ASSERT_FALSE(summary.exception);
  ASSERT_TRUE(summary.save_first);
  EXPECT_EQ(summary.first_meta_status, SnapshotKvGetStatus::kOk);
  ASSERT_TRUE(summary.save_second);
  ASSERT_TRUE(summary.cleanup);
  ASSERT_TRUE(summary.load);
  EXPECT_EQ(summary.metadata.latest_snap_id, 2U);
  EXPECT_EQ(summary.metadata.last_seq_num, 20U);
  EXPECT_EQ(summary.metadata.last_feed_seq_num, 9U);
  ASSERT_EQ(summary.orders.size(), 2U);
  EXPECT_EQ(summary.orders[0].order_id, 21U);
  EXPECT_EQ(summary.orders[1].order_id, 23U);
  ASSERT_EQ(summary.journal.size(), 2U);
  EXPECT_EQ(summary.journal[0].seq_num, 21U);
  EXPECT_EQ(summary.journal[1].seq_num, 22U);
  for (const auto& [key, value] : store_values->values) {
    static_cast<void>(value);
    EXPECT_EQ(key.find("/000000000001/ord/"), std::string::npos);
  }
}

}  // namespace
}  // namespace matchcore
