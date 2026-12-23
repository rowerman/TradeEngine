#pragma once

#include "common_ds/spin_wait.h"

namespace trading {

using common_ds::CpuRelax;
using common_ds::kSpinWaitPauseIterations;
using common_ds::SpinWait;
using common_ds::SpinWaitPolicy;

}  // namespace trading
