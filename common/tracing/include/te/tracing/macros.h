#ifndef TE_TRACING_MACROS_H
#define TE_TRACING_MACROS_H

#include "te/tracing/config.h"
#include "te/tracing/span.h"

#if TE_TRACING_ENABLED

#define TE_TRACING_DETAIL_CONCAT_IMPL(left, right) left##right
#define TE_TRACING_DETAIL_CONCAT(left, right) \
  TE_TRACING_DETAIL_CONCAT_IMPL(left, right)

#define TE_TRACE_SCOPE_EX(name,                                              \
                          trace_id,                                          \
                          parent_span_id,                                    \
                          event_id,                                          \
                          module_id,                                         \
                          arg0,                                              \
                          arg1)                                              \
  ::te::tracing::ScopedSpan name(                                           \
      (trace_id), (parent_span_id), (event_id), (module_id), (arg0), (arg1))

#define TE_TRACE_SCOPE(                                                     \
    name, trace_id, parent_span_id, event_id, module_id)                    \
  ::te::tracing::ScopedSpan name(                                           \
      (trace_id), (parent_span_id), (event_id), (module_id))

#define TE_TRACE_SPAN(trace_id, parent_span_id, event_id, module_id)         \
  ::te::tracing::ScopedSpan TE_TRACING_DETAIL_CONCAT(                       \
      te_tracing_scope_, __LINE__)(                                         \
      (trace_id), (parent_span_id), (event_id), (module_id))

#define TE_TRACE_INSTANT(                                                   \
    trace_id, parent_span_id, event_id, module_id, arg0, arg1)              \
  ::te::tracing::EmitInstant(                                               \
      (trace_id), (parent_span_id), (event_id), (module_id), (arg0), (arg1))

#define TE_TRACE_SPAN_WITH_RECORDER(name,                                   \
                                    trace_id,                               \
                                    parent_span_id,                         \
                                    event_id,                               \
                                    module_id,                              \
                                    arg0,                                   \
                                    arg1,                                   \
                                    recorder)                               \
  ::te::tracing::ScopedSpan name(                                           \
      (trace_id),                                                           \
      (parent_span_id),                                                     \
      (event_id),                                                           \
      (module_id),                                                          \
      (arg0),                                                               \
      (arg1),                                                               \
      (recorder))

#else

#define TE_TRACE_SCOPE_EX(name,                                              \
                          trace_id,                                          \
                          parent_span_id,                                    \
                          event_id,                                          \
                          module_id,                                         \
                          arg0,                                              \
                          arg1)                                              \
  ((void)0)

#define TE_TRACE_SCOPE(                                                     \
    name, trace_id, parent_span_id, event_id, module_id)                    \
  ((void)0)

#define TE_TRACE_SPAN(trace_id, parent_span_id, event_id, module_id)         \
  ((void)0)

#define TE_TRACE_INSTANT(                                                   \
    trace_id, parent_span_id, event_id, module_id, arg0, arg1)              \
  ((void)0)

#define TE_TRACE_SPAN_WITH_RECORDER(name,                                   \
                                    trace_id,                               \
                                    parent_span_id,                         \
                                    event_id,                               \
                                    module_id,                              \
                                    arg0,                                   \
                                    arg1,                                   \
                                    recorder)                               \
  ((void)0)

#endif

#endif  // TE_TRACING_MACROS_H
