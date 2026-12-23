#include "omsledger/state/idempotency.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

#include <gtest/gtest.h>

#include "raftkv/common/status.h"
#include "raftpd/metadata/id_allocator.h"

namespace {

class FakeIdempotencyStore final : public oms::IdempotencyStore {
 public:
  oms::IdempotencyReadStatus Get(std::string_view key,
                                 std::string* value) override {
    ++get_calls;
    if (read_status != oms::IdempotencyReadStatus::kFound) {
      return read_status;
    }
    const auto iterator = values.find(std::string(key));
    if (iterator == values.end()) {
      return oms::IdempotencyReadStatus::kNotFound;
    }
    if (value != nullptr) {
      *value = iterator->second;
    }
    return oms::IdempotencyReadStatus::kFound;
  }

  oms::IdempotencyInsertStatus PutIfAbsent(
      std::string_view key, std::string_view value,
      std::string* existing_value) override {
    ++put_calls;
    if (insert_status == oms::IdempotencyInsertStatus::kError) {
      return insert_status;
    }

    const std::string owned_key(key);
    if (competing_value.has_value()) {
      values[owned_key] = *competing_value;
      competing_value.reset();
      const auto existing = values.find(owned_key);
      if (existing_value != nullptr) {
        *existing_value = existing->second;
      }
      return oms::IdempotencyInsertStatus::kAlreadyExists;
    }

    const auto [iterator, inserted] =
        values.emplace(owned_key, std::string(value));
    if (!inserted) {
      if (existing_value != nullptr) {
        *existing_value = iterator->second;
      }
      return oms::IdempotencyInsertStatus::kAlreadyExists;
    }
    return oms::IdempotencyInsertStatus::kInserted;
  }

  void Seed(std::string key, std::string value) {
    values[std::move(key)] = std::move(value);
  }

  const std::string* Find(std::string_view key) const {
    const auto iterator = values.find(std::string(key));
    return iterator == values.end() ? nullptr : &iterator->second;
  }

  oms::IdempotencyReadStatus read_status{
      oms::IdempotencyReadStatus::kFound};
  oms::IdempotencyInsertStatus insert_status{
      oms::IdempotencyInsertStatus::kInserted};
  std::optional<std::string> competing_value;
  std::unordered_map<std::string, std::string> values;
  int get_calls{0};
  int put_calls{0};
};

class MemoryIdReserver {
 public:
  raftkv::Status Reserve(std::uint32_t count, std::uint64_t* first_id) {
    if (fail) {
      return raftkv::Status::IOError("injected allocation failure");
    }
    if (first_id == nullptr || count == 0) {
      return raftkv::Status::InvalidArgument("invalid reservation");
    }
    *first_id = next_id;
    next_id += count;
    ++reserve_calls;
    return raftkv::Status::OK();
  }

  std::uint64_t next_id{100};
  int reserve_calls{0};
  bool fail{false};
};

raftpd::IdAllocator MakeAllocator(MemoryIdReserver& reserver) {
  return raftpd::IdAllocator(
      [&reserver](std::uint32_t count, std::uint64_t* first_id) {
        return reserver.Reserve(count, first_id);
      },
      8);
}

TEST(IdempotencyGuardTest, BuildsCanonicalKey) {
  EXPECT_EQ(oms::IdempotencyGuard::MakeKey(11, "client-A"),
            std::optional<std::string>("oms/idem/11/client-A"));
  EXPECT_FALSE(oms::IdempotencyGuard::MakeKey(0, "client").has_value());
  EXPECT_FALSE(oms::IdempotencyGuard::MakeKey(11, "").has_value());
}

TEST(IdempotencyGuardTest, FirstSubmissionAllocatesAndPersistsOrderId) {
  FakeIdempotencyStore store;
  MemoryIdReserver reserver;
  raftpd::IdAllocator allocator = MakeAllocator(reserver);
  oms::IdempotencyGuard guard(store, allocator);

  const oms::IdempotencyResult result = guard.Resolve(11, "client-A");

  ASSERT_EQ(result.status, oms::IdempotencyStatus::kOk);
  EXPECT_TRUE(result.ok());
  EXPECT_EQ(result.order_id, 100U);
  EXPECT_FALSE(result.reused);
  ASSERT_NE(store.Find("oms/idem/11/client-A"), nullptr);
  EXPECT_EQ(*store.Find("oms/idem/11/client-A"), "100");
  EXPECT_EQ(reserver.reserve_calls, 1);
}

TEST(IdempotencyGuardTest, DuplicateSubmissionReturnsSameOrderId) {
  FakeIdempotencyStore store;
  MemoryIdReserver reserver;
  raftpd::IdAllocator allocator = MakeAllocator(reserver);
  oms::IdempotencyGuard guard(store, allocator);

  const oms::IdempotencyResult first = guard.Resolve(11, "client-A");
  const oms::IdempotencyResult second = guard.Resolve(11, "client-A");

  ASSERT_TRUE(first.ok());
  ASSERT_TRUE(second.ok());
  EXPECT_EQ(second.order_id, first.order_id);
  EXPECT_TRUE(second.reused);
  EXPECT_EQ(reserver.reserve_calls, 1);
}

TEST(IdempotencyGuardTest, DuplicateAfterRestartReusesPersistedOrderId) {
  FakeIdempotencyStore store;
  MemoryIdReserver reserver;
  raftpd::IdAllocator allocator = MakeAllocator(reserver);
  {
    oms::IdempotencyGuard first_guard(store, allocator);
    ASSERT_TRUE(first_guard.Resolve(11, "client-A").ok());
  }

  oms::IdempotencyGuard restarted_guard(store, allocator);
  const oms::IdempotencyResult result =
      restarted_guard.Resolve(11, "client-A");

  ASSERT_TRUE(result.ok());
  EXPECT_EQ(result.order_id, 100U);
  EXPECT_TRUE(result.reused);
  EXPECT_EQ(reserver.reserve_calls, 1);
}

TEST(IdempotencyGuardTest, UsesWinnerWhenConcurrentInsertAlreadyExists) {
  FakeIdempotencyStore store;
  store.competing_value = "900";
  MemoryIdReserver reserver;
  raftpd::IdAllocator allocator = MakeAllocator(reserver);
  oms::IdempotencyGuard guard(store, allocator);

  const oms::IdempotencyResult result = guard.Resolve(11, "client-A");

  ASSERT_TRUE(result.ok());
  EXPECT_EQ(result.order_id, 900U);
  EXPECT_TRUE(result.reused);
  EXPECT_EQ(reserver.reserve_calls, 1);
}

TEST(IdempotencyGuardTest, RejectsInvalidRequestBeforeStorageAccess) {
  FakeIdempotencyStore store;
  MemoryIdReserver reserver;
  raftpd::IdAllocator allocator = MakeAllocator(reserver);
  oms::IdempotencyGuard guard(store, allocator);

  EXPECT_EQ(guard.Resolve(0, "client").status,
            oms::IdempotencyStatus::kInvalidRequest);
  EXPECT_EQ(guard.Resolve(11, "").status,
            oms::IdempotencyStatus::kInvalidRequest);
  EXPECT_EQ(store.get_calls, 0);
  EXPECT_EQ(reserver.reserve_calls, 0);
}

TEST(IdempotencyGuardTest, ReportsReadFailure) {
  FakeIdempotencyStore store;
  store.read_status = oms::IdempotencyReadStatus::kError;
  MemoryIdReserver reserver;
  raftpd::IdAllocator allocator = MakeAllocator(reserver);
  oms::IdempotencyGuard guard(store, allocator);

  const oms::IdempotencyResult result = guard.Resolve(11, "client-A");

  EXPECT_EQ(result.status, oms::IdempotencyStatus::kStoreError);
  EXPECT_FALSE(result.ok());
  EXPECT_EQ(reserver.reserve_calls, 0);
}

TEST(IdempotencyGuardTest, ReportsAllocationFailureWithoutWriting) {
  FakeIdempotencyStore store;
  MemoryIdReserver reserver;
  reserver.fail = true;
  raftpd::IdAllocator allocator = MakeAllocator(reserver);
  oms::IdempotencyGuard guard(store, allocator);

  const oms::IdempotencyResult result = guard.Resolve(11, "client-A");

  EXPECT_EQ(result.status, oms::IdempotencyStatus::kAllocationError);
  EXPECT_EQ(store.put_calls, 0);
  EXPECT_EQ(store.Find("oms/idem/11/client-A"), nullptr);
}

TEST(IdempotencyGuardTest, ReportsInsertFailure) {
  FakeIdempotencyStore store;
  store.insert_status = oms::IdempotencyInsertStatus::kError;
  MemoryIdReserver reserver;
  raftpd::IdAllocator allocator = MakeAllocator(reserver);
  oms::IdempotencyGuard guard(store, allocator);

  const oms::IdempotencyResult result = guard.Resolve(11, "client-A");

  EXPECT_EQ(result.status, oms::IdempotencyStatus::kStoreError);
  EXPECT_EQ(store.put_calls, 1);
}

TEST(IdempotencyGuardTest, RejectsCorruptPersistedValues) {
  FakeIdempotencyStore store;
  store.Seed("oms/idem/11/client-A", "not-an-order-id");
  MemoryIdReserver reserver;
  raftpd::IdAllocator allocator = MakeAllocator(reserver);
  oms::IdempotencyGuard guard(store, allocator);

  const oms::IdempotencyResult result = guard.Resolve(11, "client-A");

  EXPECT_EQ(result.status, oms::IdempotencyStatus::kCorruptRecord);
  EXPECT_EQ(reserver.reserve_calls, 0);
}

TEST(IdempotencyGuardTest, RejectsCorruptCompetingValue) {
  FakeIdempotencyStore store;
  store.competing_value = "900x";
  MemoryIdReserver reserver;
  raftpd::IdAllocator allocator = MakeAllocator(reserver);
  oms::IdempotencyGuard guard(store, allocator);

  const oms::IdempotencyResult result = guard.Resolve(11, "client-A");

  EXPECT_EQ(result.status, oms::IdempotencyStatus::kCorruptRecord);
  EXPECT_EQ(result.order_id, 0U);
}

TEST(IdempotencyGuardTest, DifferentClientOrderIdsReceiveDifferentOrderIds) {
  FakeIdempotencyStore store;
  MemoryIdReserver reserver;
  raftpd::IdAllocator allocator = MakeAllocator(reserver);
  oms::IdempotencyGuard guard(store, allocator);

  const oms::IdempotencyResult first = guard.Resolve(11, "client-A");
  const oms::IdempotencyResult second = guard.Resolve(11, "client-B");

  ASSERT_TRUE(first.ok());
  ASSERT_TRUE(second.ok());
  EXPECT_NE(first.order_id, second.order_id);
  EXPECT_EQ(first.order_id, 100U);
  EXPECT_EQ(second.order_id, 101U);
}

}  // namespace
