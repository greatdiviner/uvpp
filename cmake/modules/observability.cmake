# cmake/modules/observability.cmake — uvpp observability 模块源码清单（单一来源）。

set(UVPP_OBSERVABILITY_SOURCES
  src/observability/trace.cc
  src/observability/log.cc
  src/observability/log_format.cc
  src/observability/log_sinks.cc
  src/observability/log_mmap.cc
  src/observability/log_route.cc
  src/observability/metrics.cc
)
