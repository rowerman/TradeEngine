#include "te/tracing/id_generator.h"
#include "te/tracing/types.h"

namespace te::tracing::test {

std::uint16_t TuHelperNodeId() noexcept {
  return NodeId();
}

TraceId TuHelperNextTraceId() noexcept {
  return TraceIdGenerator::NextTraceId();
}

SpanId TuHelperNextSpanId() noexcept {
  return TraceIdGenerator::NextSpanId();
}

}  // namespace te::tracing::test
