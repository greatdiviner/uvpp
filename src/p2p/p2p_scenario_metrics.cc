// uvpp - P2P observability -> ScenarioMetrics bridge (v4.10).
// SPDX-License-Identifier: MIT

#include <uvpp/p2p/p2p_scenario_metrics.h>

#include <utility>

namespace uvpp {
namespace p2p {

#if defined(UVPP_HAS_P2P_NEGOTIATION) && UVPP_HAS_P2P_NEGOTIATION && \
    defined(UVPP_HAS_TRANSPORT_METRICS) && UVPP_HAS_TRANSPORT_METRICS

P2pEventCallback MakeP2pScenarioMetricsCallback(
    std::shared_ptr<transport::ScenarioMetrics> metrics,
    transport::ConnectionTag tag) {
  if (!metrics) return {};
  return [metrics = std::move(metrics), tag](const P2pObservedEvent& event) {
    const double duration_ms = static_cast<double>(event.duration_us) / 1000.0;
    const bool has_duration = event.duration_us != 0;
    switch (event.type) {
      case P2pObservedEventType::kStunResult:
        metrics->RecordP2pStunResult(tag, event.success, has_duration ? duration_ms : -1.0);
        break;
      case P2pObservedEventType::kBinderTx:
        metrics->RecordP2pBinderTx(tag);
        break;
      case P2pObservedEventType::kBinderRx:
        metrics->RecordP2pBinderRx(tag);
        break;
      case P2pObservedEventType::kPunchResult:
        metrics->RecordP2pPunchResult(tag, event.success, has_duration ? duration_ms : -1.0);
        break;
      case P2pObservedEventType::kPathProbeSent:
        metrics->RecordP2pPathProbeSent(tag);
        break;
      case P2pObservedEventType::kPathProbeReceived:
        metrics->RecordP2pPathProbeReceived(tag, has_duration ? duration_ms : -1.0);
        break;
      case P2pObservedEventType::kPathProbeTimeout:
        metrics->RecordP2pPathProbeTimeout(tag);
        break;
      case P2pObservedEventType::kPathProbeFailed:
        metrics->RecordP2pPathProbeFailed(tag);
        break;
      case P2pObservedEventType::kPathProbePmtuFallback:
        metrics->RecordP2pPathProbePmtuFallback(tag);
        break;
      case P2pObservedEventType::kNegotiationPhase:
        metrics->RecordP2pNegotiationPhase(tag, static_cast<std::uint8_t>(event.value));
        break;
      case P2pObservedEventType::kNegotiationSelectedMode:
        metrics->RecordP2pNegotiationSelectedMode(tag,
                                                  static_cast<std::uint8_t>(event.value));
        break;
      case P2pObservedEventType::kModeSwitchRequest:
        metrics->RecordP2pModeSwitchRequested(tag);
        break;
      case P2pObservedEventType::kModeSwitch:
        metrics->RecordP2pModeSwitchResult(tag, event.success, false);
        break;
      case P2pObservedEventType::kModeSwitchRollback:
        metrics->RecordP2pModeSwitchResult(tag, false, true);
        break;
      case P2pObservedEventType::kMigrateResult:
        metrics->RecordP2pMigrateResult(tag, event.success,
                                        !event.success && event.target != 0);
        break;
      case P2pObservedEventType::kSocketPortRotated:
        metrics->RecordP2pSocketPortRotated(tag, static_cast<std::uint16_t>(event.value));
        break;
      case P2pObservedEventType::kUdpDrop:
        metrics->RecordP2pUdpDrop(tag, static_cast<std::uint8_t>(event.value));
        break;
      case P2pObservedEventType::kSignalingError:
      case P2pObservedEventType::kKeepaliveResult:
      default:
        break;
    }
  };
}

#endif

}  // namespace p2p
}  // namespace uvpp
