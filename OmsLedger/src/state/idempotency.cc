#include "omsledger/state/idempotency.h"

#include <charconv>
#include <cstdint>
#include <string>
#include <system_error>

#include "raftpd/metadata/id_allocator.h"

namespace oms {

IdempotencyGuard::IdempotencyGuard(IdempotencyStore& store,
                                   raftpd::IdAllocator& allocator) noexcept
    : store_(store), allocator_(allocator) {}

IdempotencyResult IdempotencyGuard::Resolve(
    trading::AccountId account_id, std::string_view client_order_id) {
  const std::optional<std::string> key =
      MakeKey(account_id, client_order_id);
  if (!key.has_value()) {
    return {.status = IdempotencyStatus::kInvalidRequest};
  }

  std::string stored_value;
  const IdempotencyReadStatus read_status = store_.Get(*key, &stored_value);
  if (read_status == IdempotencyReadStatus::kFound) {
    const std::optional<trading::OrderId> existing =
        DecodeOrderId(stored_value);
    if (!existing.has_value()) {
      return {.status = IdempotencyStatus::kCorruptRecord};
    }
    return {
        .status = IdempotencyStatus::kOk,
        .order_id = *existing,
        .reused = true,
    };
  }
  if (read_status == IdempotencyReadStatus::kError) {
    return {.status = IdempotencyStatus::kStoreError};
  }

  std::uint64_t allocated_id = 0;
  if (!allocator_.Allocate(&allocated_id).ok() || allocated_id == 0) {
    return {.status = IdempotencyStatus::kAllocationError};
  }

  const std::string value = std::to_string(allocated_id);
  std::string competing_value;
  const IdempotencyInsertStatus insert_status =
      store_.PutIfAbsent(*key, value, &competing_value);
  if (insert_status == IdempotencyInsertStatus::kInserted) {
    return {
        .status = IdempotencyStatus::kOk,
        .order_id = allocated_id,
        .reused = false,
    };
  }
  if (insert_status == IdempotencyInsertStatus::kError) {
    return {.status = IdempotencyStatus::kStoreError};
  }

  const std::optional<trading::OrderId> competing =
      DecodeOrderId(competing_value);
  if (!competing.has_value()) {
    return {.status = IdempotencyStatus::kCorruptRecord};
  }
  return {
      .status = IdempotencyStatus::kOk,
      .order_id = *competing,
      .reused = true,
  };
}

std::optional<std::string> IdempotencyGuard::MakeKey(
    trading::AccountId account_id, std::string_view client_order_id) {
  if (account_id == 0 || client_order_id.empty()) {
    return std::nullopt;
  }

  std::string key = "oms/idem/";
  key += std::to_string(account_id);
  key.push_back('/');
  key.append(client_order_id);
  return key;
}

std::optional<trading::OrderId> IdempotencyGuard::DecodeOrderId(
    std::string_view value) {
  if (value.empty()) {
    return std::nullopt;
  }

  std::uint64_t order_id = 0;
  const auto [end, error] =
      std::from_chars(value.data(), value.data() + value.size(), order_id);
  if (error != std::errc{} || end != value.data() + value.size() ||
      order_id == 0) {
    return std::nullopt;
  }
  return order_id;
}

}  // namespace oms
