// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/transport/kind.h>

namespace uvpp {
namespace transport {

const char* KindName(Kind kind) noexcept {
  switch (kind) {
    case Kind::kTcp: return "tcp";
    case Kind::kKcp: return "kcp";
    case Kind::kQuic: return "quic";
    case Kind::kUdp: return "udp";
    case Kind::kPipe: return "pipe";
    case Kind::kWs: return "ws";
    case Kind::kP2p: return "p2p";
  }
  return "unknown";
}

}  // namespace transport
}  // namespace uvpp
