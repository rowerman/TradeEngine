#include "algo/executors/vwap_executor.h"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <limits>

namespace algo {
namespace {

bool IsValidCatchupParticipation(double participation) noexcept {
  return std::isfinite(participation) && participation > 0.0 &&
         participation < 1.0;
}

bool ValidateAndNormalize(std::vector<double>& weights,
                          std::string* error) {
  if (weights.empty()) {
    if (error != nullptr) {
      *error = "weights must not be empty";
    }
    return false;
  }
  double sum = 0.0;
  for (double w : weights) {
    if (!std::isfinite(w)) {
      if (error != nullptr) {
        *error = "weights must be finite";
      }
      return false;
    }
    if (w < 0.0) {
      if (error != nullptr) {
        *error = "weights must be non-negative";
      }
      return false;
    }
    sum += w;
  }
  if (!std::isfinite(sum) || !(sum > 0.0)) {
    if (error != nullptr) {
      *error = "weight sum must be positive and finite";
    }
    return false;
  }
  for (double& w : weights) {
    w /= sum;
  }
  // Absorb floating-point normalization drift into the largest bucket.
  std::size_t largest = 0;
  double normalized_sum = 0.0;
  for (std::size_t i = 0; i < weights.size(); ++i) {
    normalized_sum += weights[i];
    if (weights[i] > weights[largest]) {
      largest = i;
    }
  }
  const double residual = 1.0 - normalized_sum;
  if (std::isfinite(residual) && residual != 0.0) {
    const double adjusted = weights[largest] + residual;
    if (adjusted >= 0.0) {
      weights[largest] = adjusted;
    }
  }
  return true;
}

// Floor(a * b / d) without overflowing for any uint64 a and b <= d.
// Requires d >= 1.
std::uint64_t MulDivFloor(std::uint64_t a, std::uint64_t b,
                          std::uint64_t d) noexcept {
  if (b == d) {
    return a;
  }
  const std::uint64_t q = a / d;
  const std::uint64_t r = a % d;
  const std::uint64_t high = q * b;
  std::uint64_t low = 0;
  if (r != 0 && b != 0) {
    if (r <= std::numeric_limits<std::uint64_t>::max() / b) {
      low = (r * b) / d;
    } else {
      const long double product =
          static_cast<long double>(r) * static_cast<long double>(b);
      low = static_cast<std::uint64_t>(product / static_cast<long double>(d));
    }
  }
  return high + low;
}

}  // namespace

VwapCurve::VwapCurve() : VwapCurve(DefaultUShapeCurve()) {}

VwapCurve::VwapCurve(std::vector<double> normalized_weights)
    : weights_(std::move(normalized_weights)) {}

VwapCurve VwapCurve::DefaultUShapeCurve() {
  // 16 x 15-minute buckets: heavy open/close, quiet midday.
  static constexpr double kRawWeights[] = {
      4.0, 2.5, 1.7, 1.2, 1.0, 0.9, 0.8, 0.7,
      0.7, 0.8, 0.9, 1.0, 1.2, 1.7, 2.5, 4.0};
  std::vector<double> weights(std::begin(kRawWeights), std::end(kRawWeights));
  ValidateAndNormalize(weights, nullptr);
  return VwapCurve(std::move(weights));
}

std::optional<VwapCurve> VwapCurve::FromWeights(std::vector<double> weights,
                                                std::string* error) {
  if (error != nullptr) {
    error->clear();
  }
  if (!ValidateAndNormalize(weights, error)) {
    return std::nullopt;
  }
  return VwapCurve(std::move(weights));
}

double VwapCurve::CumulativeFractionAt(double progress) const noexcept {
  if (!(progress > 0.0)) {
    return 0.0;
  }
  if (progress >= 1.0) {
    return 1.0;
  }
  if (weights_.empty()) {
    return 0.0;
  }
  const std::size_t n = weights_.size();
  const double scaled = progress * static_cast<double>(n);
  std::size_t index = static_cast<std::size_t>(scaled);
  if (index >= n) {
    index = n - 1;
  }
  const double frac = scaled - static_cast<double>(index);
  double cumulative = 0.0;
  for (std::size_t i = 0; i < index; ++i) {
    cumulative += weights_[i];
  }
  cumulative += weights_[index] * frac;
  if (!(cumulative > 0.0)) {
    return 0.0;
  }
  if (cumulative > 1.0) {
    return 1.0;
  }
  return cumulative;
}

double VwapCurve::WeightFractionBetween(double start_progress,
                                        double end_progress) const noexcept {
  if (!std::isfinite(start_progress) || !std::isfinite(end_progress)) {
    return 0.0;
  }
  const double diff =
      CumulativeFractionAt(end_progress) - CumulativeFractionAt(start_progress);
  return diff > 0.0 ? diff : 0.0;
}

const std::vector<double>& VwapCurve::Weights() const noexcept {
  return weights_;
}

bool VwapPlan::Valid() const noexcept {
  if (total_qty < 0) {
    return false;
  }
  if (total_qty > 0 && slices.empty()) {
    return false;
  }
  if (lot_size <= 0) {
    return false;
  }
  Qty sum = 0;
  double prev_cum_weight = 0.0;
  for (std::size_t i = 0; i < slices.size(); ++i) {
    const VwapSlice& slice = slices[i];
    if (slice.target_qty < 0) {
      return false;
    }
    if (side == Side::kBuy && slice.target_qty % lot_size != 0) {
      return false;
    }
    if (i > 0 && slice.fire_ts_ms < slices[i - 1].fire_ts_ms) {
      return false;
    }
    if (!std::isfinite(slice.cumulative_weight) ||
        slice.cumulative_weight < 0.0 || slice.cumulative_weight > 1.0) {
      return false;
    }
    if (slice.cumulative_weight < prev_cum_weight) {
      return false;
    }
    prev_cum_weight = slice.cumulative_weight;
    if (sum > std::numeric_limits<Qty>::max() - slice.target_qty) {
      return false;
    }
    sum += slice.target_qty;
    if (slice.target_cum_qty != sum) {
      return false;
    }
  }
  return sum == total_qty;
}

std::optional<VwapPlan> VwapExecutor::BuildPlan(const ParentOrderParams& params,
                                                const VwapConfig& config,
                                                std::string* error) {
  if (error != nullptr) {
    error->clear();
  }
  auto fail = [error](const char* message) -> std::optional<VwapPlan> {
    if (error != nullptr) {
      *error = message;
    }
    return std::nullopt;
  };

  if (params.total_qty <= 0) {
    return fail("total_qty must be positive");
  }
  if (params.lot_size <= 0) {
    return fail("lot_size must be positive");
  }
  if (params.end_ts_ms < params.start_ts_ms) {
    return fail("end_ts_ms must not precede start_ts_ms");
  }
  if (params.side == Side::kBuy && params.total_qty % params.lot_size != 0) {
    return fail("buy total_qty must be a multiple of lot_size");
  }
  if (config.num_slices < 1) {
    return fail("num_slices must be at least 1");
  }
  if (!IsValidCatchupParticipation(config.max_catchup_participation)) {
    return fail("max_catchup_participation must be finite and in (0, 1)");
  }
  const std::vector<double>& curve_weights = config.curve.Weights();
  if (curve_weights.empty()) {
    return fail("curve must not be empty");
  }
  double curve_sum = 0.0;
  for (double w : curve_weights) {
    if (!std::isfinite(w) || w < 0.0) {
      return fail("curve weights must be finite and non-negative");
    }
    curve_sum += w;
  }
  if (!std::isfinite(curve_sum) || !(curve_sum > 0.0)) {
    return fail("curve weight sum must be positive and finite");
  }

  TimestampMs cont_start = params.start_ts_ms;
  TimestampMs cont_end = params.end_ts_ms;
  if (config.use_trading_calendar) {
    cont_start = WallMsToContinuousMsClamped(params.start_ts_ms);
    cont_end = WallMsToContinuousMsClamped(params.end_ts_ms);
  }
  if (cont_end < cont_start) {
    return fail("end timestamp must not precede start timestamp");
  }

  const std::uint64_t start_u = static_cast<std::uint64_t>(cont_start);
  const std::uint64_t end_u = static_cast<std::uint64_t>(cont_end);
  const std::uint64_t duration_u = end_u - start_u;
  const std::uint64_t n = static_cast<std::uint64_t>(config.num_slices);
  const std::size_t num_slices = config.num_slices;

  std::vector<double> slice_weights(num_slices, 0.0);
  double weight_sum = 0.0;
  for (std::size_t i = 0; i < num_slices; ++i) {
    const std::uint64_t i_u = static_cast<std::uint64_t>(i);
    const std::uint64_t base0 = start_u + MulDivFloor(duration_u, i_u, n);
    const std::uint64_t base1 = start_u + MulDivFloor(duration_u, i_u + 1, n);
    double p0 = 0.0;
    double p1 = 0.0;
    if (config.use_trading_calendar) {
      p0 = static_cast<double>(base0) /
           static_cast<double>(kTotalTradingDurationMs);
      p1 = static_cast<double>(base1) /
           static_cast<double>(kTotalTradingDurationMs);
    } else if (duration_u > 0) {
      p0 = static_cast<double>(base0 - start_u) /
           static_cast<double>(duration_u);
      p1 = static_cast<double>(base1 - start_u) /
           static_cast<double>(duration_u);
    }
    const double w = config.curve.WeightFractionBetween(p0, p1);
    slice_weights[i] = w;
    weight_sum += w;
  }
  if (!(weight_sum > 0.0) || !std::isfinite(weight_sum)) {
    const double uniform = 1.0 / static_cast<double>(num_slices);
    for (double& w : slice_weights) {
      w = uniform;
    }
    weight_sum = uniform * static_cast<double>(num_slices);
  }
  for (double& w : slice_weights) {
    w /= weight_sum;
  }

  Qty odd_tail = 0;
  if (params.side == Side::kSell) {
    odd_tail = params.total_qty % params.lot_size;
  }
  const Qty whole_qty = params.total_qty - odd_tail;
  const Qty total_lots = whole_qty / params.lot_size;

  // Largest-remainder (Hamilton) allocation of whole lots.
  std::vector<Qty> lots(num_slices, 0);
  std::vector<long double> remainders(num_slices, 0.0L);
  Qty assigned_lots = 0;
  for (std::size_t i = 0; i < num_slices; ++i) {
    const long double exact =
        static_cast<long double>(slice_weights[i]) *
        static_cast<long double>(total_lots);
    Qty floor_lots = 0;
    if (exact > 0.0L) {
      const long double floored = std::floor(exact);
      if (floored >= static_cast<long double>(total_lots)) {
        floor_lots = total_lots;
      } else {
        floor_lots = static_cast<Qty>(floored);
      }
    }
    if (floor_lots > total_lots - assigned_lots) {
      floor_lots = total_lots - assigned_lots;
    }
    lots[i] = floor_lots;
    long double remainder = exact - static_cast<long double>(floor_lots);
    if (remainder < 0.0L) {
      remainder = 0.0L;
    }
    remainders[i] = remainder;
    assigned_lots += floor_lots;
  }
  Qty leftover = total_lots - assigned_lots;
  if (leftover > 0) {
    std::vector<std::size_t> order(num_slices);
    for (std::size_t i = 0; i < num_slices; ++i) {
      order[i] = i;
    }
    std::stable_sort(order.begin(), order.end(),
                     [&remainders](std::size_t a, std::size_t b) {
                       if (remainders[a] != remainders[b]) {
                         return remainders[a] > remainders[b];
                       }
                       return a < b;
                     });
    std::size_t cursor = 0;
    while (leftover > 0 && cursor < num_slices) {
      const std::size_t idx = order[cursor];
      if (lots[idx] < total_lots) {
        lots[idx] += 1;
        --leftover;
      }
      ++cursor;
    }
    // Only reachable under extreme float drift; conserve quantity exactly.
    for (std::size_t k = 0; leftover > 0 && k < num_slices; ++k) {
      const std::size_t idx = order[k];
      const Qty capacity = total_lots - lots[idx];
      if (capacity <= 0) {
        continue;
      }
      const Qty add = capacity < leftover ? capacity : leftover;
      lots[idx] += add;
      leftover -= add;
    }
  }

  VwapPlan plan;
  plan.total_qty = params.total_qty;
  plan.lot_size = params.lot_size;
  plan.side = params.side;
  plan.slices.reserve(num_slices);

  double cumulative_weight = 0.0;
  Qty cumulative_qty = 0;
  for (std::size_t i = 0; i < num_slices; ++i) {
    const std::uint64_t i_u = static_cast<std::uint64_t>(i);
    const std::uint64_t base_u = start_u + MulDivFloor(duration_u, i_u, n);
    const TimestampMs cont_t = static_cast<TimestampMs>(base_u);
    TimestampMs fire_ts_ms = cont_t;
    if (config.use_trading_calendar) {
      const std::optional<TimestampMs> wall = ContinuousMsToWallMs(cont_t);
      if (!wall.has_value()) {
        return fail("continuous time mapping out of range");
      }
      fire_ts_ms = *wall;
    }

    const bool is_last = (i + 1 == num_slices);
    if (is_last) {
      cumulative_weight = 1.0;
    } else {
      cumulative_weight += slice_weights[i];
      if (cumulative_weight > 1.0) {
        cumulative_weight = 1.0;
      }
    }

    Qty target_qty = lots[i] * params.lot_size;
    if (is_last && params.side == Side::kSell) {
      target_qty += odd_tail;
    }
    cumulative_qty += target_qty;

    VwapSlice slice;
    slice.index = i;
    slice.fire_ts_ms = fire_ts_ms;
    slice.cumulative_weight = cumulative_weight;
    slice.target_cum_qty = cumulative_qty;
    slice.target_qty = target_qty;
    plan.slices.push_back(slice);
  }

  return plan;
}

Qty VwapExecutor::ComputeCatchupOrderQty(
    const ParentOrder& parent, const VwapPlan& plan, TimestampMs now_ms,
    Qty market_vol_since_last_slice, double max_catchup_participation,
    bool use_trading_calendar) noexcept {
  (void)use_trading_calendar;
  if (parent.state != ParentState::kActive) {
    return 0;
  }
  if (!plan.Valid()) {
    return 0;
  }
  if (!parent.CheckInvariant()) {
    return 0;
  }
  if (parent.side != plan.side || parent.lot_size != plan.lot_size ||
      parent.total_qty != plan.total_qty) {
    return 0;
  }
  if (parent.remaining_qty <= 0) {
    return 0;
  }
  if (parent.lot_size <= 0) {
    return 0;
  }
  if (parent.filled_qty < 0) {
    return 0;
  }
  if (!IsValidCatchupParticipation(max_catchup_participation)) {
    return 0;
  }
  if (market_vol_since_last_slice < 0) {
    return 0;
  }

  Qty target_cum_qty = 0;
  for (const VwapSlice& slice : plan.slices) {
    if (slice.fire_ts_ms <= now_ms) {
      target_cum_qty = slice.target_cum_qty;
    } else {
      break;
    }
  }
  if (target_cum_qty <= 0) {
    return 0;
  }

  if (parent.filled_qty >= target_cum_qty) {
    return 0;
  }
  Qty deficit = target_cum_qty - parent.filled_qty;
  for (const Qty leaves : {parent.pending_new_leaves, parent.live_leaves,
                           parent.pending_cancel_leaves}) {
    if (leaves >= deficit) {
      return 0;
    }
    deficit -= leaves;
  }

  const long double cap_ld =
      std::floor(static_cast<long double>(max_catchup_participation) *
                 static_cast<long double>(market_vol_since_last_slice));
  Qty catchup_cap = 0;
  if (!(cap_ld > 0.0L)) {
    catchup_cap = 0;
  } else if (cap_ld >=
             static_cast<long double>(std::numeric_limits<Qty>::max())) {
    catchup_cap = std::numeric_limits<Qty>::max();
  } else {
    catchup_cap = static_cast<Qty>(cap_ld);
  }
  if (catchup_cap <= 0) {
    return 0;
  }

  Qty raw_qty = deficit;
  if (catchup_cap < raw_qty) {
    raw_qty = catchup_cap;
  }
  if (parent.remaining_qty < raw_qty) {
    raw_qty = parent.remaining_qty;
  }
  if (raw_qty <= 0) {
    return 0;
  }

  const Qty lot = parent.lot_size;
  if (parent.side == Side::kBuy) {
    return raw_qty - (raw_qty % lot);
  }
  if (parent.remaining_qty < lot) {
    return raw_qty == parent.remaining_qty ? parent.remaining_qty : 0;
  }
  return raw_qty - (raw_qty % lot);
}

}  // namespace algo
