#ifndef RAFTKV_COMMON_MPSC_QUEUE_H_
#define RAFTKV_COMMON_MPSC_QUEUE_H_

#include "common_ds/blocking_mpsc_queue.h"

namespace raftkv {

template <typename T>
using MpscQueue = common_ds::BlockingMpscQueue<T>;

}  // namespace raftkv

#endif  // RAFTKV_COMMON_MPSC_QUEUE_H_
