#include "tradebridge/runtime_traits.h"

#include <gtest/gtest.h>

#include <type_traits>

namespace {

struct InProcTransport {};
struct ShmBusTransport {};

using InProcSelection = tradebridge::TransportFor<
    tradebridge::TransportTag::InProc, InProcTransport, ShmBusTransport>;
using ShmBusSelection = tradebridge::TransportFor<
    tradebridge::TransportTag::ShmBus, InProcTransport, ShmBusTransport>;

static_assert(std::is_same_v<InProcSelection, InProcTransport>);
static_assert(std::is_same_v<ShmBusSelection, ShmBusTransport>);
static_assert(
    tradebridge::TransportTraits<tradebridge::TransportTag::InProc>::
        kImplemented);
static_assert(
    !tradebridge::TransportTraits<tradebridge::TransportTag::ShmBus>::
        kImplemented);

TEST(RuntimeTraitsTest, SelectsTransportImplementationAtCompileTime) {
  EXPECT_EQ(static_cast<std::uint8_t>(
                tradebridge::TransportTag::InProc),
            0U);
  EXPECT_EQ(static_cast<std::uint8_t>(
                tradebridge::TransportTag::ShmBus),
            1U);
  EXPECT_TRUE((std::is_same_v<InProcSelection, InProcTransport>));
  EXPECT_TRUE((std::is_same_v<ShmBusSelection, ShmBusTransport>));
}

}  // namespace
