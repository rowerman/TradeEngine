#pragma once

#include "common_ds/lock_free_mpsc_queue.h"

namespace matchcore {

template <typename T, std::size_t Capacity>
using MpscQueue = common_ds::LockFreeMpscQueue<T, Capacity>;

}  // namespace matchcore
