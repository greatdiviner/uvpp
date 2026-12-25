// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>

#include <cstdint>

namespace uvpp {
namespace transport {

/// Transport identifiers shared by routes, connection contexts and metrics.
///
/// The first three values are the ones `Router` dials today; the rest exist so a
/// `ConnectionContext` can describe accepted/WS/P2P connections without a second
/// enum. Appending values keeps the existing numeric values stable.
enum class Kind : std::uint8_t {
  kTcp = 0,
  kKcp = 1,
  kQuic = 2,
  kUdp = 3,
  kPipe = 4,
  kWs = 5,
  kP2p = 6,
};

/// Stable lowercase spelling used in logs and metric labels.
UVPP_API const char* KindName(Kind kind) noexcept;

}  // namespace transport
}  // namespace uvpp
