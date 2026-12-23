#pragma once

#include "common_ds/channel_concepts.h"

namespace trading {

template <typename Channel, typename T>
concept OrderInputChannel = common_ds::InputChannel<Channel, T>;

template <typename Channel, typename T>
concept EventOutputChannel = common_ds::OutputChannel<Channel, T>;

}  // namespace trading
