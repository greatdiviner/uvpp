# cmake/modules/resilience.cmake — uvpp resilience 模块源码清单（单一来源）。

set(UVPP_RESILIENCE_SOURCES
  src/resilience/throttle.cc
  src/resilience/quality.cc
  src/resilience/probe.cc
  src/resilience/bandwidth_estimator.cc
  src/resilience/rate_limit.cc
)

set(UVPP_RESILIENCE_TAP_SOURCES
  src/resilience/tap.cc
)

set(UVPP_RESILIENCE_FEC_SOURCES
  src/resilience/fec.cc
)
