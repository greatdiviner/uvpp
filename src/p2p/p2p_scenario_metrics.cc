// uvpp - P2P observability -> ScenarioMetrics bridge (v4.10).
// SPDX-License-Identifier: MIT

#include <uvpp/p2p/p2p_scenario_metrics.h>

#include <utility>

namespace uvpp {
namespace p2p {

#if defined(UVPP_HAS_P2P_NEGOTIATION) && UVPP_HAS_P2P_NEGOTIATION && \
    defined(UVPP_HAS_TRANSPORT_METRICS) && UVPP_HAS_TRANSPORT_METRICS

EventCallback MakeP2pScenarioMetricsCallback(
    std::shared_ptr<transport::ScenarioMetrics> metrics,
    transport::ConnectionTag tag) {
  if (!metrics) return {};
  return [metrics = std::move(metrics), tag](const ObservedEvent& event) {
    const double duration_ms = static_cast<double>(event.duration_us) / 1000.0;
    const bool has_duration = event.duration_us != 0;
    switch (event.type) {
      case ObservedEventType::kStunResult:
        metrics->RecordP2pStunResult(tag, event.success, has_duration ? duration_ms : -1.0);
        break;
      case ObservedEventType::kBinderTx:
        metrics->RecordP2pBinderTx(tag);
        break;
      case ObservedEventType::kBinderRx:
        metrics->RecordP2pBinderRx(tag);
        break;
      case ObservedEventType::kPunchResult:
        metrics->RecordP2pPunchResult(tag, event.success, has_duration ? duration_ms : -1.0);
        break;
      case ObservedEventType::kPathProbeSent:
        metrics->RecordP2pPathProbeSent(tag);
        break;
      case ObservedEventType::kPathProbeReceived:
        metrics->RecordP2pPathProbeReceived(tag, has_duration ? duration_ms : -1.0);
        break;
      case ObservedEventType::kPathProbeTimeout:
        metrics->RecordP2pPathProbeTimeout(tag);
        break;
      case ObservedEventType::kPathProbeFailed:
        metrics->RecordP2pPathProbeFailed(tag);
        break;
      case ObservedEventType::kPathProbePmtuFallback:
        metrics->RecordP2pPathProbePmtuFallback(tag);
        break;
      case ObservedEventType::kNegotiationPhase:
        metrics->RecordP2pNegotiationPhase(tag, static_cast<std::uint8_t>(event.value));
        break;
      case ObservedEventType::kNegotiationSelectedMode:
        metrics->RecordP2pNegotiationSelectedMode(tag,
                                                  static_cast<std::uint8_t>(event.value));
        break;
      case ObservedEventType::kModeSwitchRequest:
        metrics->RecordP2pModeSwitchRequested(tag);
        break;
      case ObservedEventType::kModeSwitch:
        metrics->RecordP2pModeSwitchResult(tag, event.success, false);
        break;
      case ObservedEventType::kModeSwitchRollback:
        metrics->RecordP2pModeSwitchResult(tag, false, true);
        break;
      case ObservedEventType::kMigrateResult:
        metrics->RecordP2pMigrateResult(tag, event.success,
                                        !event.success && event.target != 0);
        break;
      case ObservedEventType::kSocketPortRotated:
        metrics->RecordP2pSocketPortRotated(tag, static_cast<std::uint16_t>(event.value));
        break;
      case ObservedEventType::kUdpDrop:
        metrics->RecordP2pUdpDrop(tag, static_cast<std::uint8_t>(event.value));
        break;
      case ObservedEventType::kSignalingError:
      case ObservedEventType::kKeepaliveResult:
      default:
        break;
    }
  };
}

#endif

}  // namespace p2p
}  // namespace uvpp
