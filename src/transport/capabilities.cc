// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/transport/capabilities.h>

#include <uvpp/core/tlv.h>

#include <algorithm>
#include <cstdint>
#include <string>
#include <utility>

namespace uvpp {
namespace transport {
namespace {

enum Tag : std::uint32_t {
  kTagVersion = 1,
  kTagTransports = 2,
  kTagEncryption = 3,
  kTagFec = 4,
  kTagCompression = 5,
  kTagCongestion = 6,
  kTagMultipath = 7,
  kTagRoles = 8,
  kTagExtensions = 9,
};

bool IsKnownTag(std::uint32_t tag) noexcept {
  return tag >= kTagVersion && tag <= kTagExtensions;
}

Result<std::uint32_t> ReadField(const tlv::Map& map, std::uint32_t tag, bool required,
                                std::uint32_t fallback) {
  if (!map.Has(tag)) {
    if (required) return Error(UV_EPROTO);
    return fallback;
  }
  auto value = map.GetUint(tag);
  if (!value) return Error(value.error());
  if (*value > 0xFFFFFFFFull) return Error(UV_EPROTO);
  return static_cast<std::uint32_t>(*value);
}

Capabilities Intersect(const Capabilities& a, const Capabilities& b) {
  Capabilities out;
  out.version = std::min(a.version, b.version);
  out.transports = a.transports & b.transports;
  out.encryption = a.encryption & b.encryption;
  out.fec = a.fec & b.fec;
  out.compression = a.compression & b.compression;
  out.congestion = a.congestion & b.congestion;
  out.multipath = a.multipath & b.multipath;
  out.roles = a.roles & b.roles;
  return out;
}

}  // namespace

Capabilities LocalCapabilities() {
  Capabilities c;
  c.version = cap::kVersion;
  c.transports = cap::kTcp | cap::kUdp | cap::kPipe | cap::kP2p;
#if defined(UVPP_HAS_FEC) && UVPP_HAS_FEC
  c.transports |= cap::kKcp;
  c.fec = cap::kFecNone | cap::kFecReedSolomon;
#else
  c.fec = cap::kFecNone;
#endif
#if defined(UVPP_HAS_KCP) && UVPP_HAS_KCP
  c.transports |= cap::kKcp;
#endif
#if defined(UVPP_HAS_QUIC) && UVPP_HAS_QUIC
  c.transports |= cap::kQuic;
#endif
#if defined(UVPP_HAS_HTTP) && UVPP_HAS_HTTP
  c.transports |= cap::kHttp | cap::kWs;
#endif
  c.encryption = cap::kPlain;
#if defined(UVPP_HAS_TLS) && UVPP_HAS_TLS
  c.encryption |= cap::kTls | cap::kMtls;
#endif
  c.compression = cap::kCompressionNone;
#if defined(UVPP_HAS_ZLIB) && UVPP_HAS_ZLIB
  c.compression |= cap::kCompressionDeflate;
#endif
  c.congestion = cap::kCcCubic;
  c.multipath = cap::kMultipathNone;
  c.roles = cap::kRoleClient | cap::kRoleServer | cap::kRoleP2p;
  return c;
}

Capabilities LegacyCapabilities() {
  Capabilities c;
  c.version = 0;
  c.transports = cap::kTcp;
  c.encryption = cap::kPlain;
  c.fec = cap::kFecNone;
  c.compression = cap::kCompressionNone;
  c.congestion = cap::kCcCubic;
  c.multipath = cap::kMultipathNone;
  c.roles = cap::kRoleClient | cap::kRoleServer | cap::kRoleP2p;
  return c;
}

std::string EncodeCapabilities(const Capabilities& c) {
  std::string out;
  tlv::Writer writer(&out);
  writer.WriteUint(kTagVersion, c.version);
  writer.WriteUint(kTagTransports, c.transports);
  writer.WriteUint(kTagEncryption, c.encryption);
  writer.WriteUint(kTagFec, c.fec);
  writer.WriteUint(kTagCompression, c.compression);
  writer.WriteUint(kTagCongestion, c.congestion);
  writer.WriteUint(kTagMultipath, c.multipath);
  writer.WriteUint(kTagRoles, c.roles);
  for (const auto& raw : c.unknown_fields) writer.WriteRaw(raw);
  if (!writer.ok()) return {};
  return out;
}

Result<Capabilities> DecodeCapabilities(std::string_view body) {
  if (body.empty()) return Error(UV_EPROTO);
  auto parsed = tlv::Map::Parse(body);
  if (!parsed) return Error(parsed.error());
  const tlv::Map& map = *parsed;

  auto version = ReadField(map, kTagVersion, true, 0);
  if (!version) return Error(version.error());
  if (*version == 0 || *version > 255) return Error(UV_EPROTO);

  Capabilities c;
  c.version = static_cast<std::uint8_t>(*version);
  auto transports = ReadField(map, kTagTransports, false, 0);
  if (!transports) return Error(transports.error());
  auto encryption = ReadField(map, kTagEncryption, false, 0);
  if (!encryption) return Error(encryption.error());
  auto fec = ReadField(map, kTagFec, false, 0);
  if (!fec) return Error(fec.error());
  auto compression = ReadField(map, kTagCompression, false, 0);
  if (!compression) return Error(compression.error());
  auto congestion = ReadField(map, kTagCongestion, false, 0);
  if (!congestion) return Error(congestion.error());
  auto multipath = ReadField(map, kTagMultipath, false, 0);
  if (!multipath) return Error(multipath.error());
  auto roles = ReadField(map, kTagRoles, false, 0);
  if (!roles) return Error(roles.error());
  c.transports = *transports;
  c.encryption = *encryption;
  c.fec = *fec;
  c.compression = *compression;
  c.congestion = *congestion;
  c.multipath = *multipath;
  c.roles = *roles;
  for (const auto& field : map.fields()) {
    if (!IsKnownTag(field.tag)) c.unknown_fields.emplace_back(field.raw);
  }
  return c;
}

NegotiationResult Negotiate(const Capabilities& local, const Capabilities& peer) {
  NegotiationResult result;
  result.local = local;
  result.peer = peer;
  result.agreed = Intersect(local, peer);
  result.agreed.unknown_fields.clear();
  result.legacy_peer = peer.version == 0;
  result.compatible = result.agreed.transports != 0 && result.agreed.roles != 0;
  return result;
}

NegotiationResult Negotiate(const Capabilities& local, bool peer_supports_capabilities) {
  if (peer_supports_capabilities) return Negotiate(local, local);
  auto result = Negotiate(local, LegacyCapabilities());
  result.legacy_peer = true;
  return result;
}

CapabilityPolicy CapabilityPolicy::Default() {
  CapabilityPolicy policy;
  const Capabilities base = LocalCapabilities();
  policy.client = base;
  policy.client.roles = cap::kRoleClient | cap::kRoleServer;
  policy.server_to_server = base;
  policy.server_to_server.roles = cap::kRoleClient | cap::kRoleServer;
  policy.server_to_server.encryption = base.encryption;
  policy.p2p = base;
  policy.p2p.roles = cap::kRoleP2p;
  policy.p2p.transports = base.transports & (cap::kTcp | cap::kUdp | cap::kKcp | cap::kQuic |
                                             cap::kP2p | cap::kWs);
  if (policy.p2p.transports == 0) policy.p2p.transports = cap::kP2p | cap::kUdp;
  return policy;
}

Capabilities CapabilityPolicy::For(ConnectionTag tag) const {
  switch (tag) {
    case ConnectionTag::kServerToServer: return server_to_server;
    case ConnectionTag::kP2pPeer: return p2p;
    case ConnectionTag::kClient:
    case ConnectionTag::kUnknown:
    default: return client;
  }
}

NegotiationResult CapabilityPolicy::NegotiateFor(ConnectionTag tag,
                                                 const Capabilities& peer) const {
  return Negotiate(For(tag), peer);
}

Task<Result<NegotiationResult>> ExchangeCapabilities(Stream& stream,
                                                     const Capabilities& local,
                                                     CancelToken token,
                                                     std::size_t max_bytes) {
  if (max_bytes < 8) co_return Error(UV_EINVAL);
  const std::string payload = EncodeCapabilities(local);
  if (payload.empty() || payload.size() > max_bytes) co_return Error(UV_EMSGSIZE);

  std::string frame;
  frame.reserve(4 + payload.size());
  const auto size = static_cast<std::uint32_t>(payload.size());
  frame.push_back(static_cast<char>((size >> 24) & 0xFF));
  frame.push_back(static_cast<char>((size >> 16) & 0xFF));
  frame.push_back(static_cast<char>((size >> 8) & 0xFF));
  frame.push_back(static_cast<char>(size & 0xFF));
  frame += payload;

  auto written = co_await stream.Write(frame, token);
  if (!written) co_return Error(written.error());
  auto header = co_await stream.ReadExactly(4, token);
  if (!header) co_return Error(header.error());
  const auto* h = reinterpret_cast<const unsigned char*>(header->data());
  const std::uint32_t peer_size = (static_cast<std::uint32_t>(h[0]) << 24) |
                                  (static_cast<std::uint32_t>(h[1]) << 16) |
                                  (static_cast<std::uint32_t>(h[2]) << 8) |
                                  static_cast<std::uint32_t>(h[3]);
  if (peer_size == 0 || peer_size > max_bytes) co_return Error(UV_EMSGSIZE);
  auto body = co_await stream.ReadExactly(peer_size, token);
  if (!body) co_return Error(body.error());
  auto peer = DecodeCapabilities(*body);
  if (!peer) co_return Error(peer.error());
  co_return Negotiate(local, *peer);
}

}  // namespace transport
}  // namespace uvpp
