// uvpp - bridge from typed P2P observability events to transport::ScenarioMetrics (v4.10).
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>
#include <uvpp/p2p/p2p_metrics.h>
#include <uvpp/transport/metrics.h>

#include <memory>

namespace uvpp {
namespace p2p {

#if defined(UVPP_HAS_P2P_NEGOTIATION) && UVPP_HAS_P2P_NEGOTIATION && \
    defined(UVPP_HAS_TRANSPORT_METRICS) && UVPP_HAS_TRANSPORT_METRICS

/// Returns a callback that folds P2P events into one fixed tag bucket of
/// ScenarioMetrics.  No IP, peer id, tenant or other high-cardinality value is
/// accepted by the sink.
UVPP_API EventCallback MakeP2pScenarioMetricsCallback(
    std::shared_ptr<transport::ScenarioMetrics> metrics,
    transport::ConnectionTag tag = transport::ConnectionTag::kP2pPeer);

#endif

}  // namespace p2p
}  // namespace uvpp
