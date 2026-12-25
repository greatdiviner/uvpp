// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

/// @file transport/capabilities.h
/// @brief Connection capability bitmap exchange and negotiation (v3.68).
///
/// Capabilities are encoded as TLV fields so unknown extensions survive a decode /
/// re-encode round trip. Two peers intersect their bitmaps; unsupported bits are
/// ignored, and a legacy peer without a capability packet degrades to the
/// conservative TCP baseline via `Negotiate(local, false)` or
/// `LegacyCapabilities()`.
#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/core/stream.h>
#include <uvpp/core/task.h>
#include <uvpp/transport/context.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace uvpp {
namespace transport {

namespace cap {
inline constexpr std::uint8_t kVersion = 1;

// Bitmap values are wire-visible: only append new bits, never renumber.
inline constexpr std::uint32_t kTcp = 1u << 0;
inline constexpr std::uint32_t kKcp = 1u << 1;
inline constexpr std::uint32_t kQuic = 1u << 2;
inline constexpr std::uint32_t kUdp = 1u << 3;
inline constexpr std::uint32_t kPipe = 1u << 4;
inline constexpr std::uint32_t kWs = 1u << 5;
inline constexpr std::uint32_t kP2p = 1u << 6;
inline constexpr std::uint32_t kHttp = 1u << 7;

inline constexpr std::uint32_t kPlain = 1u << 0;
inline constexpr std::uint32_t kTls = 1u << 1;
inline constexpr std::uint32_t kMtls = 1u << 2;
inline constexpr std::uint32_t kDtls = 1u << 3;

inline constexpr std::uint32_t kFecNone = 1u << 0;
inline constexpr std::uint32_t kFecReedSolomon = 1u << 1;

inline constexpr std::uint32_t kCompressionNone = 1u << 0;
inline constexpr std::uint32_t kCompressionDeflate = 1u << 1;

inline constexpr std::uint32_t kCcCubic = 1u << 0;
inline constexpr std::uint32_t kCcBbr = 1u << 1;
inline constexpr std::uint32_t kCcLowLatency = 1u << 2;

inline constexpr std::uint32_t kMultipathNone = 1u << 0;
inline constexpr std::uint32_t kMultipathParallel = 1u << 1;
inline constexpr std::uint32_t kMultipathMigration = 1u << 2;

inline constexpr std::uint32_t kRoleClient = 1u << 0;
inline constexpr std::uint32_t kRoleServer = 1u << 1;
inline constexpr std::uint32_t kRoleP2p = 1u << 2;
}  // namespace cap

struct Capabilities {
  std::uint8_t version = cap::kVersion;
  std::uint32_t transports = 0;
  std::uint32_t encryption = 0;
  std::uint32_t fec = 0;
  std::uint32_t compression = 0;
  std::uint32_t congestion = 0;
  std::uint32_t multipath = 0;
  std::uint32_t roles = 0;
  /// Unknown TLV fields preserved verbatim for forwarding / re-encode.
  std::vector<std::string> unknown_fields;

  bool operator==(const Capabilities& other) const {
    return version == other.version && transports == other.transports &&
           encryption == other.encryption && fec == other.fec &&
           compression == other.compression && congestion == other.congestion &&
           multipath == other.multipath && roles == other.roles &&
           unknown_fields == other.unknown_fields;
  }
};

/// Capabilities compiled into this build (compile-time feature switches).
UVPP_API Capabilities LocalCapabilities();
/// Conservative baseline used when talking to a peer with no capability packet.
UVPP_API Capabilities LegacyCapabilities();
UVPP_API std::string EncodeCapabilities(const Capabilities& capabilities);
UVPP_API Result<Capabilities> DecodeCapabilities(std::string_view body);

struct NegotiationResult {
  Capabilities local;
  Capabilities peer;
  Capabilities agreed;
  bool legacy_peer = false;
  /// True when at least one transport and one role bit are common.
  bool compatible = false;
};

/// Intersect two capability bitmaps. Unknown extensions are ignored (not copied).
UVPP_API NegotiationResult Negotiate(const Capabilities& local, const Capabilities& peer);
/// Degrade to the legacy baseline when the peer does not send capability packets.
UVPP_API NegotiationResult Negotiate(const Capabilities& local, bool peer_supports_capabilities);

/// Per-scenario defaults (client / server-to-server / P2P).
struct CapabilityPolicy {
  Capabilities client;
  Capabilities server_to_server;
  Capabilities p2p;

  static UVPP_API CapabilityPolicy Default();
  Capabilities For(ConnectionTag tag) const;
  NegotiationResult NegotiateFor(ConnectionTag tag, const Capabilities& peer) const;
};

/// Exchange capability packets on an established stream.
///
/// Wire format: 4-byte big-endian length + TLV body. Both sides write their packet
/// before reading, so it works on full-duplex streams. The token bounds the whole
/// exchange (use `Deadline` for a timeout).
UVPP_API Task<Result<NegotiationResult>> ExchangeCapabilities(
    Stream& stream, const Capabilities& local, CancelToken token = {},
    std::size_t max_bytes = 64 * 1024);

}  // namespace transport
}  // namespace uvpp
