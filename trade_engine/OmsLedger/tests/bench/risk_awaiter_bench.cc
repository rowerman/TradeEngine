#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <new>

#include "omsledger/coro/risk_awaiter.h"
#include "raftproxy/coro/task.h"
#include "trading_common/events.h"

namespace {

constexpr std::size_t kWarmupRequests = 10'000;
constexpr std::size_t kMeasuredRequests = 100'000;

std::atomic<std::size_t> allocation_count{0};

struct AwaitResult {
  trading::RiskDecision decision{};
};

trading::RiskOrderRequest MakeRequest(std::uint64_t req_id) {
  return {
      .command =
          trading::OrderCommand{
              .req_id = req_id,
              .cmd_type = trading::CmdType::kNewOrder,
              .side = trading::Side::kBuy,
              .order_type = trading::OrderType::kLimit,
              .symbol_id = 1,
              .order_id = req_id,
              .account_id = 1,
              .price = 10'000,
              .qty = 100,
              .timestamp_ns = req_id,
          },
      .fee_terms = {},
  };
}

trading::RiskDecision MakeDecision(std::uint64_t req_id) {
  return trading::RiskDecision{
      .req_id = req_id,
      .order_id = req_id,
      .account_id = 1,
      .risk_price = 10'000,
      .approved_qty = 100,
      .frozen_amount = 1'000'000,
      .cmd_type = trading::CmdType::kNewOrder,
      .approved = true,
      .reject_reason = trading::RejectReason::kNone,
  };
}

__attribute__((noinline)) raftproxy::Task<void> AwaitDecision(
    oms::PendingRiskTable& table, trading::RiskOrderRequest request,
    AwaitResult* result) {
  result->decision = co_await oms::RiskAwaiter(
      table, std::move(request),
      [](const trading::RiskOrderRequest&) { return true; });
}

template <typename Table>
void CompleteAndDrain(Table& table,
                      const trading::RiskDecision& decision) {
  static_cast<void>(table.Complete(decision));
  if constexpr (requires { table.RunCallbacks(); }) {
    table.RunCallbacks();
  }
}

void RunRequests(oms::PendingRiskTable& table, std::size_t request_count) {
  for (std::size_t index = 0; index < request_count; ++index) {
    const std::uint64_t req_id = index + 1;
    AwaitResult result;
    raftproxy::Task<void> task =
        AwaitDecision(table, MakeRequest(req_id), &result);
    task.Resume();
    CompleteAndDrain(table, MakeDecision(req_id));
    if (!task.Done() || result.decision.req_id != req_id) {
      std::cerr << "risk awaiter benchmark request failed\n";
      std::exit(1);
    }
  }
}

}  // namespace

void* operator new(std::size_t size) {
  allocation_count.fetch_add(1, std::memory_order_relaxed);
  if (void* memory = std::malloc(size == 0 ? 1 : size)) {
    return memory;
  }
  throw std::bad_alloc{};
}

void* operator new[](std::size_t size) {
  return ::operator new(size);
}

void operator delete(void* memory) noexcept {
  std::free(memory);
}

void operator delete[](void* memory) noexcept {
  std::free(memory);
}

void operator delete(void* memory, std::size_t) noexcept {
  std::free(memory);
}

void operator delete[](void* memory, std::size_t) noexcept {
  std::free(memory);
}

int main(int argc, char**) {
  if (argc != 1) {
    std::cerr << "Usage: risk_awaiter_bench\n";
    return 2;
  }

  oms::PendingRiskTable table;
  RunRequests(table, kWarmupRequests);
  const std::size_t allocations_before =
      allocation_count.load(std::memory_order_relaxed);
  const auto started = std::chrono::steady_clock::now();
  RunRequests(table, kMeasuredRequests);
  const auto elapsed = std::chrono::steady_clock::now() - started;
  const std::size_t allocations =
      allocation_count.load(std::memory_order_relaxed) -
      allocations_before;
  const double elapsed_ns =
      static_cast<double>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed)
              .count());

  std::cout << "requests," << kMeasuredRequests << "\n";
  std::cout << "allocations," << allocations << "\n";
  std::cout << "allocations_per_request,"
            << static_cast<double>(allocations) /
                   static_cast<double>(kMeasuredRequests)
            << "\n";
  std::cout << "ns_per_request,"
            << elapsed_ns / static_cast<double>(kMeasuredRequests) << "\n";
}
