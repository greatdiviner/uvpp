// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>

#include <cstdint>
#include <functional>
#include <string>

namespace uvpp {

/// Explicit connection lifecycle, so upper layers do not have to infer state
/// from a Read() returning UV_EOF.
enum class ConnectionState : std::uint8_t {
  kIdle,
  kConnecting,
  kConnected,
  kDegraded,
  kClosing,
  kClosed,
  kFailed,
};

UVPP_API const char* ConnectionStateName(ConnectionState state) noexcept;

/// Callback invoked on the connection's loop thread when state changes.
using OnStateChange =
    std::function<void(ConnectionState previous, ConnectionState next, const std::string& reason)>;

/// Small reusable state machine that de-duplicates transitions and fans out to
/// one callback. It never blocks and never throws.
class UVPP_API ConnectionStateTracker {
 public:
  ConnectionStateTracker() = default;

  ConnectionState state() const noexcept { return state_; }
  void SetCallback(OnStateChange callback);
  void SetInitialState(ConnectionState state) noexcept { state_ = state; }

  /// Returns true when |next| differs from the current state; transitions from a
  /// terminal state (kClosed/kFailed) back to active states are allowed only
  /// through Reset()/SetInitialState() to keep callers honest.
  bool Transition(ConnectionState next, std::string reason = {});

  /// Forces a reset for reconnect attempts (no callback).
  void Reset() noexcept;

 private:
  ConnectionState state_ = ConnectionState::kIdle;
  OnStateChange callback_;
};

}  // namespace uvpp
