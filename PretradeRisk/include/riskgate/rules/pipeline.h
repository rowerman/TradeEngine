#pragma once

#include <tuple>
#include <type_traits>
#include <utility>

#include "riskgate/rules/concepts.h"

namespace riskgate {

// 按模板参数顺序执行规则，任一规则拒绝后立即停止。
template <typename... Rules>
class RiskPipeline {
 public:
  explicit RiskPipeline(Rules... rules)
      : rules_(std::move(rules)...) {}

  template <typename Context>
    requires(RiskRule<Rules, Context> && ...)
  trading::RiskDecision Evaluate(
      const trading::RiskOrderRequest& request,
      Context& context,
      const RiskConfig& config) const {
    trading::RiskDecision result = MakePassDecision(request.command);
    if constexpr (sizeof...(Rules) > 0) {
      std::apply(
          [&](const auto&... rule) {
            const bool all_passed =
                ((result = rule.Check(request, context, config),
                  result.approved) &&
                 ...);
            static_cast<void>(all_passed);
          },
          rules_);
    }
    return result;
  }

 private:
  std::tuple<Rules...> rules_;
};

}  // namespace riskgate
