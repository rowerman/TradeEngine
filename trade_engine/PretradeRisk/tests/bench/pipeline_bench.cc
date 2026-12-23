#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <memory>
#include <string_view>
#include <vector>

#include "riskgate/rules/cancel_ratio_rule.h"
#include "riskgate/rules/concepts.h"
#include "riskgate/rules/pipeline.h"
#include "riskgate/rules/price_cage_rule.h"
#include "trading_common/events.h"

namespace {

constexpr std::size_t kRequestCount = 1024;
constexpr std::size_t kWarmupIterations = 100'000;
constexpr std::size_t kMeasuredIterations = 10'000'000;
constexpr std::size_t kRounds = 5;

struct BenchContext {
  riskgate::RateLimitState rate_limit;
};

class RequestIdRule {
 public:
  bool Check(
      const trading::RiskOrderRequest& request,
      BenchContext&,
      const riskgate::RiskConfig&,
      trading::RiskDecision& decision) const {
    if (request.command.req_id == 0) {
      return riskgate::RejectInPlace(
          decision, trading::RejectReason::kInvalidOrder);
    }
    return true;
  }
};

class SymbolRule {
 public:
  bool Check(
      const trading::RiskOrderRequest& request,
      BenchContext&,
      const riskgate::RiskConfig&,
      trading::RiskDecision& decision) const {
    if (request.command.symbol_id == 0) {
      return riskgate::RejectInPlace(
          decision, trading::RejectReason::kInvalidOrder);
    }
    return true;
  }
};

class PriceRule {
 public:
  bool Check(
      const trading::RiskOrderRequest& request,
      BenchContext&,
      const riskgate::RiskConfig&,
      trading::RiskDecision& decision) const {
    if (request.command.price <= 0 ||
        request.command.price > 1'000'000) {
      return riskgate::RejectInPlace(
          decision, trading::RejectReason::kPriceOutsideLimit);
    }
    return true;
  }
};

class QuantityRule {
 public:
  bool Check(
      const trading::RiskOrderRequest& request,
      BenchContext&,
      const riskgate::RiskConfig&,
      trading::RiskDecision& decision) const {
    if (request.command.qty <= 0 ||
        request.command.qty > 1'000'000) {
      return riskgate::RejectInPlace(
          decision, trading::RejectReason::kInvalidOrder);
    }
    return true;
  }
};

class VirtualRiskRule {
 public:
  virtual ~VirtualRiskRule() = default;

  virtual trading::RiskDecision Check(
      const trading::RiskOrderRequest& request,
      BenchContext& context,
      const riskgate::RiskConfig& config) const = 0;
};

template <typename Rule>
class VirtualRuleAdapter final : public VirtualRiskRule {
 public:
  trading::RiskDecision Check(
      const trading::RiskOrderRequest& request,
      BenchContext& context,
      const riskgate::RiskConfig& config) const override {
    trading::RiskDecision decision =
        riskgate::MakePassDecision(request.command);
    static_cast<void>(
        rule_.Check(request, context, config, decision));
    return decision;
  }

 private:
  Rule rule_;
};

class VirtualPipeline {
 public:
  VirtualPipeline()
      : rules_{std::make_unique<VirtualRuleAdapter<RequestIdRule>>(),
               std::make_unique<VirtualRuleAdapter<SymbolRule>>(),
               std::make_unique<VirtualRuleAdapter<PriceRule>>(),
               std::make_unique<VirtualRuleAdapter<QuantityRule>>(),
               std::make_unique<VirtualRuleAdapter<
                   riskgate::CancelRatioRule>>(),
               std::make_unique<VirtualRuleAdapter<
                   riskgate::PriceCageRule>>()} {}

  trading::RiskDecision Evaluate(
      const trading::RiskOrderRequest& request,
      BenchContext& context,
      const riskgate::RiskConfig& config) const {
    trading::RiskDecision result =
        riskgate::MakePassDecision(request.command);
    for (const std::unique_ptr<VirtualRiskRule>& rule : rules_) {
      result = rule->Check(request, context, config);
      if (!result.approved) {
        break;
      }
    }
    return result;
  }

 private:
  std::array<std::unique_ptr<VirtualRiskRule>, 6> rules_;
};

using StaticPipeline =
    riskgate::RiskPipeline<RequestIdRule, SymbolRule, PriceRule,
                           QuantityRule, riskgate::CancelRatioRule,
                           riskgate::PriceCageRule>;

struct BenchmarkResult {
  double median_ns_per_operation{0.0};
  double median_total_ns{0.0};
  std::uint64_t checksum{0};
};

template <typename T>
void DoNotOptimize(const T& value) {
#if defined(__GNUC__) || defined(__clang__)
  asm volatile("" : : "r,m"(value) : "memory");
#else
  static_cast<void>(value);
#endif
}

std::vector<trading::RiskOrderRequest> MakeRequests() {
  std::vector<trading::RiskOrderRequest> requests(kRequestCount);
  for (std::size_t index = 0; index < requests.size(); ++index) {
    requests[index] = trading::RiskOrderRequest{
        .command =
            trading::OrderCommand{
                .req_id = index + 1,
                .cmd_type = trading::CmdType::kNewOrder,
                .side = trading::Side::kBuy,
                .order_type = trading::OrderType::kLimit,
                .symbol_id = 7,
                .order_id = index + 1,
                .account_id = 9,
                .price = 105'000,
                .qty = 100,
                .timestamp_ns = index,
            },
        .fee_terms = {},
    };
  }
  return requests;
}

riskgate::RiskConfig MakeConfig() {
  riskgate::RiskConfig config;
  config.price_cage_ratio_bps = 200;
  config.symbol_limits.emplace(
      7, riskgate::SymbolLimitConfig{
             .prev_close_price = 105'000,
             .upper_limit_price = 115'500,
             .lower_limit_price = 94'500,
             .tick_size = 100,
         });
  return config;
}

template <typename Pipeline>
std::uint64_t RunIterations(
    const Pipeline& pipeline, const BenchContext& context,
    const riskgate::RiskConfig& config,
    const std::vector<trading::RiskOrderRequest>& requests,
    std::size_t iterations) {
  BenchContext mutable_context = context;
  std::uint64_t checksum = 0;
  for (std::size_t iteration = 0; iteration < iterations; ++iteration) {
    const trading::RiskDecision decision = pipeline.Evaluate(
        requests[iteration & (kRequestCount - 1)],
        mutable_context, config);
    checksum += decision.req_id + decision.approved_qty +
                static_cast<std::uint64_t>(decision.reject_reason);
  }
  DoNotOptimize(checksum);
  return checksum;
}

template <typename Pipeline>
BenchmarkResult Measure(
    const Pipeline& pipeline,
    const std::vector<trading::RiskOrderRequest>& requests) {
  const BenchContext context;
  const riskgate::RiskConfig config = MakeConfig();
  static_cast<void>(
      RunIterations(pipeline, context, config, requests,
                    kWarmupIterations));

  std::vector<double> total_ns_samples;
  total_ns_samples.reserve(kRounds);
  std::uint64_t checksum = 0;
  for (std::size_t round = 0; round < kRounds; ++round) {
    const auto start = std::chrono::steady_clock::now();
    checksum =
        RunIterations(pipeline, context, config, requests,
                      kMeasuredIterations);
    const auto end = std::chrono::steady_clock::now();
    total_ns_samples.push_back(
        std::chrono::duration<double, std::nano>(end - start).count());
  }

  const auto median = total_ns_samples.begin() +
                      static_cast<std::ptrdiff_t>(kRounds / 2);
  std::nth_element(total_ns_samples.begin(), median,
                   total_ns_samples.end());
  const double median_total_ns = *median;
  return BenchmarkResult{
      .median_ns_per_operation =
          median_total_ns / static_cast<double>(kMeasuredIterations),
      .median_total_ns = median_total_ns,
      .checksum = checksum,
  };
}

bool SameDecision(const trading::RiskDecision& left,
                  const trading::RiskDecision& right) {
  return left.req_id == right.req_id &&
         left.order_id == right.order_id &&
         left.account_id == right.account_id &&
         left.risk_price == right.risk_price &&
         left.approved_qty == right.approved_qty &&
         left.cmd_type == right.cmd_type &&
         left.approved == right.approved &&
         left.reject_reason == right.reject_reason;
}

bool VerifyEquivalent(const StaticPipeline& static_pipeline,
                      const VirtualPipeline& virtual_pipeline,
                      const std::vector<trading::RiskOrderRequest>& requests) {
  BenchContext static_context;
  BenchContext virtual_context;
  const riskgate::RiskConfig config = MakeConfig();
  std::array<trading::RiskOrderRequest, 5> cases{
      requests.front(), requests.front(), requests.front(),
      requests.front(), requests.front()};
  cases[1].command.req_id = 0;
  cases[2].command.symbol_id = 0;
  cases[3].command.price = 0;
  cases[4].command.qty = 0;
  for (const trading::RiskOrderRequest& request : cases) {
    if (!SameDecision(
            static_pipeline.Evaluate(request, static_context, config),
            virtual_pipeline.Evaluate(request, virtual_context, config))) {
      return false;
    }
  }
  return true;
}

void PrintResult(std::string_view name, const BenchmarkResult& result) {
  std::cout << std::left << std::setw(24) << name
            << " median=" << std::fixed << std::setprecision(3)
            << result.median_ns_per_operation << " ns/op, round="
            << std::setprecision(3) << result.median_total_ns / 1'000'000.0
            << " ms\n";
}

}  // namespace

int main() {
  static_assert(riskgate::RiskRule<RequestIdRule, BenchContext>);
  static_assert(riskgate::RiskRule<SymbolRule, BenchContext>);
  static_assert(riskgate::RiskRule<PriceRule, BenchContext>);
  static_assert(riskgate::RiskRule<QuantityRule, BenchContext>);
  static_assert(
      riskgate::RiskRule<riskgate::CancelRatioRule, BenchContext>);
  static_assert(
      riskgate::RiskRule<riskgate::PriceCageRule, BenchContext>);

  const std::vector<trading::RiskOrderRequest> requests =
      MakeRequests();
  const StaticPipeline static_pipeline{
      RequestIdRule{}, SymbolRule{}, PriceRule{}, QuantityRule{},
      riskgate::CancelRatioRule{}, riskgate::PriceCageRule{}};
  const VirtualPipeline virtual_pipeline;
  if (!VerifyEquivalent(static_pipeline, virtual_pipeline, requests)) {
    std::cerr << "static and virtual pipelines produced different decisions\n";
    return 1;
  }

  const BenchmarkResult static_result =
      Measure(static_pipeline, requests);
  const BenchmarkResult virtual_result =
      Measure(virtual_pipeline, requests);
  if (static_result.checksum != virtual_result.checksum) {
    std::cerr << "static and virtual checksums differ: "
              << static_result.checksum << " vs "
              << virtual_result.checksum << '\n';
    return 1;
  }

  std::cout << "RiskPipeline dispatch benchmark\n"
            << "iterations/round=" << kMeasuredIterations
            << ", rounds=" << kRounds
            << ", rules=6, warmup=" << kWarmupIterations
            << ", requests=" << kRequestCount << '\n';
  PrintResult("compile-time pipeline", static_result);
  PrintResult("virtual rule list", virtual_result);
  std::cout << "latency(static/virtual)=" << std::setprecision(3)
            << static_result.median_ns_per_operation /
                   virtual_result.median_ns_per_operation
            << "x, latency(virtual/static)="
            << virtual_result.median_ns_per_operation /
                   static_result.median_ns_per_operation
            << "x, checksum=" << static_result.checksum << '\n';
  return 0;
}
