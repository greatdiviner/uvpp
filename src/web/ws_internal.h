// uvpp - internal WebSocket dial helper (not installed).
// SPDX-License-Identifier: MIT
#pragma once

#include <uvpp/web/websocket.h>

#include <memory>
#include <string>

namespace uvpp {
namespace ws {
namespace detail {

/// What the handshake response carried when it was not a 101, so the high
/// level client can implement redirect policy (W-36) without a second HTTP
/// parser.
struct DialInfo {
  int http_status = 0;
  std::string location;
};

/// `ws::Dial` with the non-101 status/location reported through |info|.
Task<Result<std::shared_ptr<Connection>>> DialWithInfo(std::shared_ptr<Stream> stream,
                                                       const HandshakeOptions& handshake,
                                                       const Options& options,
                                                       std::shared_ptr<DialInfo> info,
                                                       CancelToken token);

}  // namespace detail
}  // namespace ws
}  // namespace uvpp
