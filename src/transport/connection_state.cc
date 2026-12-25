// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/transport/connection_state.h>

#include <utility>

namespace uvpp {

const char* ConnectionStateName(ConnectionState state) noexcept {
  switch (state) {
    case ConnectionState::kIdle: return "idle";
    case ConnectionState::kConnecting: return "connecting";
    case ConnectionState::kConnected: return "connected";
    case ConnectionState::kDegraded: return "degraded";
    case ConnectionState::kClosing: return "closing";
    case ConnectionState::kClosed: return "closed";
    case ConnectionState::kFailed: return "failed";
  }
  return "unknown";
}

void ConnectionStateTracker::SetCallback(OnStateChange callback) {
  callback_ = std::move(callback);
}

bool ConnectionStateTracker::Transition(ConnectionState next, std::string reason) {
  if (next == state_) return false;
  const ConnectionState previous = state_;
  state_ = next;
  if (callback_) callback_(previous, next, reason);
  return true;
}

void ConnectionStateTracker::Reset() noexcept {
  state_ = ConnectionState::kIdle;
}

}  // namespace uvpp
