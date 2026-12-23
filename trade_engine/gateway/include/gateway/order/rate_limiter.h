#pragma once

#include "common_ds/token_bucket_rate_limiter.h"

namespace gateway::order {

using TokenBucketConfig = common_ds::NanotokenBucketConfig;
using TokenBucketRateLimiter = common_ds::NanotokenBucket;

}  // namespace gateway::order
