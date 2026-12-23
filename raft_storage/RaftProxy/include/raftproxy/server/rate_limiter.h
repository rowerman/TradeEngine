#ifndef RAFTPROXY_SERVER_RATE_LIMITER_H_
#define RAFTPROXY_SERVER_RATE_LIMITER_H_

#include "common_ds/token_bucket_rate_limiter.h"

namespace raftproxy {

using TokenBucketRateLimiter = common_ds::ThreadSafeTokenBucket;

}  // namespace raftproxy

#endif  // RAFTPROXY_SERVER_RATE_LIMITER_H_
