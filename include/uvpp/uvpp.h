// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

/// Global umbrella header: includes all module umbrellas plus version.h.
/// Prefer <uvpp/<module>.h> (e.g. <uvpp/core.h>, <uvpp/transport.h>) when only
/// one module is needed, or a specific <uvpp/<module>/<name>.h> for the
/// smallest include footprint.

#include <uvpp/core.h>
#include <uvpp/platform.h>
#include <uvpp/transport.h>
#include <uvpp/web.h>
#include <uvpp/p2p.h>
#include <uvpp/signaling.h>
#include <uvpp/pcdn.h>
#if defined(UVPP_HAS_CONFIG) && UVPP_HAS_CONFIG
#include <uvpp/config.h>
#endif

#if defined(UVPP_HAS_REGISTRY) && UVPP_HAS_REGISTRY
#include <uvpp/registry.h>
#endif

#if defined(UVPP_HAS_PROTOBUF) && UVPP_HAS_PROTOBUF
#include <uvpp/proto.h>
#endif
#include <uvpp/resilience.h>
#include <uvpp/observability.h>
#include <uvpp/rpc.h>
#include <uvpp/version.h>
