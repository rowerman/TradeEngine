#include <gtest/gtest.h>

#include "common_ds/broadcast_ring_buffer.h"
#include "common_ds/channel_concepts.h"
#include "common_ds/inproc_channel_adapter.h"
#include "common_ds/lock_free_mpsc_queue.h"
#include "common_ds/spsc_ring_buffer.h"

namespace {

TEST(CommonDsCpp20Test, AdaptersSatisfyChannelConcepts) {
  common_ds::SpscRingBuffer<int, 8> spsc;
  common_ds::InProcQueueAdapter spsc_adapter(spsc);
  static_assert(common_ds::OutputChannel<decltype(spsc_adapter), int>);
  static_assert(common_ds::InputChannel<decltype(spsc_adapter), int>);
  EXPECT_TRUE(spsc_adapter.TryPush(11));
  int out = 0;
  EXPECT_TRUE(spsc_adapter.TryPop(out));
  EXPECT_EQ(out, 11);

  common_ds::LockFreeMpscQueue<int, 8> mpsc;
  common_ds::InProcQueueAdapter mpsc_adapter(mpsc);
  static_assert(common_ds::OutputChannel<decltype(mpsc_adapter), int>);
  static_assert(common_ds::InputChannel<decltype(mpsc_adapter), int>);
  EXPECT_TRUE(mpsc_adapter.TryPush(22));
  EXPECT_TRUE(mpsc_adapter.TryPop(out));
  EXPECT_EQ(out, 22);

  common_ds::BroadcastRingBuffer<int, 8> bcast;
  common_ds::BroadcastRingBuffer<int, 8>::ConsumerCursor cursor(bcast);
  common_ds::InProcQueueAdapter bcast_pub(bcast);
  common_ds::InProcQueueAdapter bcast_sub(cursor);
  static_assert(common_ds::OutputChannel<decltype(bcast_pub), int>);
  static_assert(common_ds::InputChannel<decltype(bcast_sub), int>);
  EXPECT_TRUE(bcast_pub.TryPush(33));
  EXPECT_TRUE(bcast_sub.TryPop(out));
  EXPECT_EQ(out, 33);
}

}  // namespace
