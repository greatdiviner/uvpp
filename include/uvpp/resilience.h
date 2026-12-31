// uvpp resilience module umbrella header.
// Include this to get the whole module, or include a specific header under
// <uvpp/resilience/...> for a smaller dependency footprint.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/resilience/bandwidth_estimator.h>
#include <uvpp/resilience/circuit_breaker.h>
#if UVPP_HAS_FEC
#include <uvpp/resilience/fec.h>
#endif  // UVPP_HAS_FEC
#include <uvpp/resilience/probe.h>
#include <uvpp/resilience/quality.h>
#include <uvpp/resilience/rate_limit.h>
#include <uvpp/resilience/tap.h>
#include <uvpp/resilience/throttle.h>
