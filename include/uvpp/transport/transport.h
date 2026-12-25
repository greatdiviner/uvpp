// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

/// Convenience umbrella for the transport-layer value types introduced by the
/// unified transport plan (v3.66).
#include <uvpp/transport/address.h>
#include <uvpp/transport/context.h>
#include <uvpp/transport/kind.h>
#if defined(UVPP_HAS_TRANSPORT_MANAGER) && UVPP_HAS_TRANSPORT_MANAGER
#include <uvpp/transport/manager.h>
#include <uvpp/transport/node.h>
#endif
#if defined(UVPP_HAS_TRANSPORT_NEGOTIATE) && UVPP_HAS_TRANSPORT_NEGOTIATE
#include <uvpp/transport/capabilities.h>
#endif
#if defined(UVPP_HAS_TRANSPORT_ADAPTERS) && UVPP_HAS_TRANSPORT_ADAPTERS
#include <uvpp/transport/stream_adapter.h>
#endif
#if defined(UVPP_HAS_TRANSPORT_MULTIPATH) && UVPP_HAS_TRANSPORT_MULTIPATH
#include <uvpp/transport/migration.h>
#include <uvpp/transport/path_set.h>
#endif
#if defined(UVPP_HAS_TRANSPORT_POLICY) && UVPP_HAS_TRANSPORT_POLICY
#include <uvpp/transport/access_policy.h>
#include <uvpp/transport/qos_policy.h>
#include <uvpp/transport/security_profile.h>
#endif
#if defined(UVPP_HAS_TRANSPORT_METRICS) && UVPP_HAS_TRANSPORT_METRICS
#include <uvpp/transport/metrics.h>
#endif
#if defined(UVPP_HAS_DISCOVERY) && UVPP_HAS_DISCOVERY
#include <uvpp/signaling/discovery.h>
#endif
