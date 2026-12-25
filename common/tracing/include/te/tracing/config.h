#ifndef TE_TRACING_CONFIG_H
#define TE_TRACING_CONFIG_H

#ifndef TE_TRACING_ENABLED
#define TE_TRACING_ENABLED 1
#endif

#if (TE_TRACING_ENABLED != 0) && (TE_TRACING_ENABLED != 1)
#error "TE_TRACING_ENABLED must be 0 or 1"
#endif

#endif
