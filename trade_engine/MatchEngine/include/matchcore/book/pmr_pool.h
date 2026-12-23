#pragma once

#include "common_ds/fixed_object_pool.h"

namespace matchcore {

template <typename T, std::size_t Capacity>
using OrderPool = common_ds::FixedObjectPool<T, Capacity>;

}  // namespace matchcore
