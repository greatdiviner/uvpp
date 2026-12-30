// uvpp - low-cardinality P2P observability events (v4.10).
//
// Modules emit fixed typed events through an optional callback; no remote IP,
// peer id, tenant or other unbounded value is ever put into a label.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>

#include <cstdint>
#include <functional>

namespace uvpp {

enum class ObservedEventType : std::uint8_t {
  kStunResult = 1,
  kBinderTx = 2,
  kBinderRx = 3,
  kPunchResult = 4,
  kPathProbeSent = 5,
  kPathProbeReceived = 6,
  kPathProbeTimeout = 7,
  kPathProbeFailed = 8,
  kPathProbePmtuFallback = 9,
  kNegotiationPhase = 10,
  kNegotiationSelectedMode = 11,
  kModeSwitch = 12,
  kMigrateResult = 13,
  kSocketPortRotated = 14,
  kUdpDrop = 15,
  kSignalingError = 16,
  kKeepaliveResult = 17,
  kModeSwitchRequest = 18,
  kModeSwitchRollback = 19,
};
using P2pObservedEventType [[deprecated("use ObservedEventType")]] = ObservedEventType;


enum class UdpDropReason : std::uint8_t {
  kTooShort = 1,
  kUnknownMagic = 2,
  kUnknownType = 3,
  kMalformed = 4,
  kUnsupported = 5,
  kRateLimited = 6,
  kPerSourceLimited = 7,
  kNoSink = 8,
  kOther = 9,
};
using P2pUdpDropReason [[deprecated("use UdpDropReason")]] = UdpDropReason;


struct UVPP_API ObservedEvent {
  ObservedEventType type = ObservedEventType::kUdpDrop;
  bool success = false;
  int status = 0;
  /// Mode / negotiation phase / drop reason / final port / keepalive sequence.
  std::uint32_t value = 0;
  /// Secondary fixed value (mode-switch target, migration security bucket...).
  std::uint32_t target = 0;
  std::uint64_t duration_us = 0;
};
using P2pObservedEvent [[deprecated("use ObservedEvent")]] = ObservedEvent;


using EventCallback = std::function<void(const ObservedEvent&)>;
using P2pEventCallback [[deprecated("use EventCallback")]] = EventCallback;


inline void EmitP2pEvent(const EventCallback& callback,
                         const ObservedEvent& event) {
  if (callback) callback(event);
}

}  // namespace uvpp