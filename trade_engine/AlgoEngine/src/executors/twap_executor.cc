#include "algo/executors/twap_executor.h"

#include <cmath>
#include <limits>
#include <random>

namespace algo {
namespace {

bool IsValidJitterRatio(double ratio) noexcept {
  return std::isfinite(ratio) && ratio >= 0.0 && ratio < 0.5;
}

// Floor(a * b / d) without overflowing for any uint64 a and b < d.
// Requires d >= 1.
std::uint64_t MulDivFloor(std::uint64_t a, std::uint64_t b,
                          std::uint64_t d) noexcept {
  const std::uint64_t q = a / d;
  const std::uint64_t r = a % d;
  // b < d implies q * b <= q * (d - 1) < a, so no overflow.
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

// floor(scale * ratio) clamped to int64 range so the result can be used as a
// uniform_int_distribution bound.
std::int64_t ScaledToInt64(std::uint64_t scale, double ratio) noexcept {
  if (scale == 0 || ratio == 0.0) {
    return 0;
  }
  const long double scaled =
      static_cast<long double>(scale) * static_cast<long double>(ratio);
  const long double cap =
      static_cast<long double>(std::numeric_limits<std::int64_t>::max());
  if (scaled >= cap) {
    return std::numeric_limits<std::int64_t>::max();
  }
  return static_cast<std::int64_t>(scaled);
}

std::uint64_t ClampOffset(std::uint64_t base_u, std::uint64_t start_u,
                          std::uint64_t end_u, std::int64_t delta) noexcept {
  if (delta > 0) {
    const std::uint64_t d = static_cast<std::uint64_t>(delta);
    const std::uint64_t room = end_u - base_u;
    return d >= room ? end_u : base_u + d;
  }
  if (delta < 0) {
    // delta is drawn from [-INT64_MAX, INT64_MAX], so -(delta + 1) + 1 is
    // safe and cannot overflow.
    const std::uint64_t d =
        static_cast<std::uint64_t>(-(delta + 1)) + std::uint64_t{1};
    const std::uint64_t room = base_u - start_u;
    return d >= room ? start_u : base_u - d;
  }
  return base_u;
}

}  // namespace

bool TwapPlan::Valid() const noexcept {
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
  for (std::size_t i = 0; i < slices.size(); ++i) {
    const TwapSlice& slice = slices[i];
    if (slice.target_qty < 0) {
      return false;
    }
    if (side == Side::kBuy && slice.target_qty % lot_size != 0) {
      return false;
    }
    if (i > 0 && slice.fire_ts_ms < slices[i - 1].fire_ts_ms) {
      return false;
    }
    if (sum > std::numeric_limits<Qty>::max() - slice.target_qty) {
      return false;
    }
    sum += slice.target_qty;
  }
  return sum == total_qty;
}

std::optional<TwapPlan> TwapExecutor::BuildPlan(const ParentOrderParams& params,
                                                const TwapConfig& config,
                                                std::string* error) {
  if (error != nullptr) {
    error->clear();
  }
  auto fail = [error](const char* message) -> std::optional<TwapPlan> {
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
  if (!IsValidJitterRatio(config.time_jitter_ratio)) {
    return fail("time_jitter_ratio must be finite and in [0, 0.5)");
  }
  if (!IsValidJitterRatio(config.qty_jitter_ratio)) {
    return fail("qty_jitter_ratio must be finite and in [0, 0.5)");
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

  const std::uint64_t interval_u = duration_u / n;
  const std::int64_t max_time_delta =
      ScaledToInt64(interval_u, config.time_jitter_ratio);
  std::uniform_int_distribution<std::int64_t> time_dist(-max_time_delta,
                                                        max_time_delta);
  std::mt19937_64 time_rng(config.seed);

  // Quantity base distribution in whole lots.
  const Qty lot = params.lot_size;
  Qty odd_tail = 0;
  if (params.side == Side::kSell) {
    odd_tail = params.total_qty % lot;
  }
  const Qty whole_qty = params.total_qty - odd_tail;
  const Qty total_lots = whole_qty / lot;

  Qty base_lots = 0;
  Qty rem_lots = 0;
  if (static_cast<std::uint64_t>(config.num_slices) >
      static_cast<std::uint64_t>(total_lots)) {
    base_lots = 0;
    rem_lots = total_lots;
  } else {
    const Qty n_qty = static_cast<Qty>(config.num_slices);
    base_lots = total_lots / n_qty;
    rem_lots = total_lots % n_qty;
  }

  std::mt19937_64 qty_rng(config.seed ^ 0x9e3779b97f4a7c15ULL);
  Qty remaining_lots = total_lots;

  TwapPlan plan;
  plan.total_qty = params.total_qty;
  plan.lot_size = params.lot_size;
  plan.side = params.side;
  plan.slices.reserve(config.num_slices);

  std::uint64_t prev_t_u = start_u;
  for (std::size_t i = 0; i < config.num_slices; ++i) {
    const std::uint64_t i_u = static_cast<std::uint64_t>(i);
    const std::uint64_t base_u =
        start_u + MulDivFloor(duration_u, i_u, n);
    std::int64_t delta = 0;
    if (max_time_delta > 0) {
      delta = time_dist(time_rng);
    }
    std::uint64_t t_u = ClampOffset(base_u, start_u, end_u, delta);
    if (i > 0 && (t_u - start_u) < (prev_t_u - start_u)) {
      t_u = prev_t_u;
    }
    prev_t_u = t_u;

    const TimestampMs cont_t = static_cast<TimestampMs>(t_u);
    TimestampMs fire_ts_ms = cont_t;
    if (config.use_trading_calendar) {
      const std::optional<TimestampMs> wall = ContinuousMsToWallMs(cont_t);
      if (!wall.has_value()) {
        return fail("continuous time mapping out of range");
      }
      fire_ts_ms = *wall;
    }

    const bool is_last = (i + 1 == config.num_slices);
    const Qty slice_base_lots =
        base_lots + (i_u < static_cast<std::uint64_t>(rem_lots) ? 1 : 0);
    Qty slice_lots = 0;
    if (is_last) {
      // Last slice absorbs the quantity residual so conservation is exact.
      slice_lots = remaining_lots;
    } else {
      Qty proposed = slice_base_lots;
      if (config.qty_jitter_ratio > 0.0 && slice_base_lots > 0) {
        const std::int64_t max_qty_delta =
            ScaledToInt64(static_cast<std::uint64_t>(slice_base_lots),
                          config.qty_jitter_ratio);
        std::uniform_int_distribution<std::int64_t> qty_dist(-max_qty_delta,
                                                             max_qty_delta);
        const std::int64_t qty_delta = qty_dist(qty_rng);
        proposed = slice_base_lots + static_cast<Qty>(qty_delta);
      }
      if (proposed < 0) {
        proposed = 0;
      }
      if (proposed > remaining_lots) {
        proposed = remaining_lots;
      }
      slice_lots = proposed;
      remaining_lots -= slice_lots;
    }

    Qty target_qty = slice_lots * lot;
    if (is_last) {
      target_qty += odd_tail;
    }

    TwapSlice slice;
    slice.index = i;
    slice.fire_ts_ms = fire_ts_ms;
    slice.target_qty = target_qty;
    plan.slices.push_back(slice);
  }

  return plan;
}

std::size_t TwapExecutor::ScheduleOnEngine(
    AlgoEngine& engine, ParentOrderId parent_id, const TwapPlan& plan,
    OrderType order_type, Price price,
    std::vector<TimerId>* out_timer_ids) {
  if (!plan.Valid()) {
    return 0;
  }
  const ParentOrder* parent = engine.FindParent(parent_id);
  if (parent == nullptr || parent->state != ParentState::kActive ||
      parent->side != plan.side || parent->lot_size != plan.lot_size ||
      parent->total_qty != plan.total_qty) {
    return 0;
  }
  std::size_t scheduled = 0;
  for (const TwapSlice& slice : plan.slices) {
    if (slice.target_qty <= 0) {
      continue;
    }
    const Qty qty = slice.target_qty;
    const TimerId timer_id = engine.TimerWheel().ScheduleAt(
        slice.fire_ts_ms,
        [&engine, parent_id, qty, price, order_type](TimerId) {
          engine.SubmitChildOrder(parent_id, qty, price, order_type);
        });
    if (out_timer_ids != nullptr) {
      out_timer_ids->push_back(timer_id);
    }
    ++scheduled;
  }
  return scheduled;
}

}  // namespace algo
