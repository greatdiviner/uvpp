// uvpp - UVNP v2 wire formats, fixed Binder/Probe packets and the built-in
// minimal proto3 wire codec (no libprotobuf / protoc dependency).
//
// Design: docs/PLAN-P2P-UNIFIED-NEGOTIATION.md §2.3 / §9 / §10 (v4.07).

#include "uvpp/p2p/p2p_wire.h"

#include <uv.h>

#include <algorithm>
#include <cstring>
#include <tuple>
#include <utility>
#include <vector>

namespace uvpp {

#if defined(UVPP_HAS_P2P_NEGOTIATION) && UVPP_HAS_P2P_NEGOTIATION

namespace {

constexpr std::uint8_t kUvnpMagic[4] = {'U', 'V', 'N', 'P'};
constexpr std::uint8_t kStunMagic[4] = {0x21, 0x12, 0xA4, 0x42};

void AppendU16(std::string* out, std::uint16_t v) {
  out->push_back(static_cast<char>(v & 0xFF));
  out->push_back(static_cast<char>((v >> 8) & 0xFF));
}

void AppendU32(std::string* out, std::uint32_t v) {
  for (int i = 0; i < 4; ++i) out->push_back(static_cast<char>((v >> (8 * i)) & 0xFF));
}

void AppendU64(std::string* out, std::uint64_t v) {
  for (int i = 0; i < 8; ++i) out->push_back(static_cast<char>((v >> (8 * i)) & 0xFF));
}

std::uint16_t ReadU16(std::span<const std::uint8_t> b, std::size_t off) {
  return static_cast<std::uint16_t>(b[off]) |
         static_cast<std::uint16_t>(static_cast<std::uint16_t>(b[off + 1]) << 8);
}

std::uint32_t ReadU32(std::span<const std::uint8_t> b, std::size_t off) {
  std::uint32_t v = 0;
  for (int i = 0; i < 4; ++i) v |= static_cast<std::uint32_t>(b[off + i]) << (8 * i);
  return v;
}

std::uint64_t ReadU64(std::span<const std::uint8_t> b, std::size_t off) {
  std::uint64_t v = 0;
  for (int i = 0; i < 8; ++i) v |= static_cast<std::uint64_t>(b[off + i]) << (8 * i);
  return v;
}

bool ValidV1Type(std::uint8_t type) noexcept {
  return type >= static_cast<std::uint8_t>(P2pMessageType::kOffer) &&
         type <= static_cast<std::uint8_t>(P2pMessageType::kAbort);
}

bool ValidUvnpFlagsForType(std::uint8_t type, std::uint16_t flags) noexcept {
  if ((flags & static_cast<std::uint16_t>(~kUvnpFlagKnownMask)) != 0) return false;
  // Binder and Probe are fixed binary formats and never carry a Protobuf body.
  if ((type == static_cast<std::uint8_t>(UvnpMsgType::kBinder) ||
       type == static_cast<std::uint8_t>(UvnpMsgType::kProbePing)) &&
      (flags & kUvnpFlagProtobuf) != 0) {
    return false;
  }
  // Negotiation and signaling payloads are Protobuf-only in version 2.
  if ((type == static_cast<std::uint8_t>(UvnpMsgType::kP2pNegotiate) ||
       UvnpIsSignalingMsgType(type)) &&
      (flags & kUvnpFlagProtobuf) == 0) {
    return false;
  }
  return true;
}

std::size_t MaxBodyForType(std::uint8_t type) noexcept {
  switch (static_cast<UvnpMsgType>(type)) {
    case UvnpMsgType::kBinder:
      return kUvnpMaxBinderBytes - kUvnpHeaderBytes;
    case UvnpMsgType::kProbePing:
      return kUvnpMaxProbeBytes - kUvnpHeaderBytes;
    case UvnpMsgType::kP2pNegotiate:
      return kUvnpMaxNegotiateBytes - kUvnpHeaderBytes;
    case UvnpMsgType::kKcpPayload:
    case UvnpMsgType::kQuicPayload:
      return kUvnpMaxDatagramBytes - kUvnpHeaderBytes;
    case UvnpMsgType::kSignalingFirst:
    case UvnpMsgType::kSignalingLast:
      return kUvnpMaxSignalingBytes - kUvnpHeaderBytes;
    default:
      return 0;
  }
}

bool ValidateBinderFields(const UvnpBinderMessage& binder) noexcept {
  return (binder.flags & static_cast<std::uint16_t>(~kUvnpFlagKnownMask)) == 0 &&
         (binder.flags & kUvnpFlagProtobuf) == 0;
}

bool ValidateProbeFields(const UvnpProbeMessage& probe) noexcept {
  if ((probe.flags & static_cast<std::uint16_t>(~kUvnpFlagKnownMask)) != 0) return false;
  if ((probe.flags & kUvnpFlagProtobuf) != 0) return false;
  return true;
}

}  // namespace

bool UvnpIsStunMagic(std::span<const std::uint8_t> bytes) noexcept {
  return bytes.size() >= sizeof(kStunMagic) &&
         std::memcmp(bytes.data(), kStunMagic, sizeof(kStunMagic)) == 0;
}

bool UvnpIsKnownMsgType(std::uint8_t type) noexcept {
  switch (static_cast<UvnpMsgType>(type)) {
    case UvnpMsgType::kBinder:
    case UvnpMsgType::kProbePing:
    case UvnpMsgType::kP2pNegotiate:
    case UvnpMsgType::kKcpPayload:
    case UvnpMsgType::kQuicPayload:
      return true;
    default:
      return UvnpIsSignalingMsgType(type);
  }
}

bool UvnpIsSignalingMsgType(std::uint8_t type) noexcept {
  return type >= static_cast<std::uint8_t>(UvnpMsgType::kSignalingFirst) &&
         type <= static_cast<std::uint8_t>(UvnpMsgType::kSignalingLast);
}

bool UvnpIsDataPayloadType(std::uint8_t type) noexcept {
  return type == static_cast<std::uint8_t>(UvnpMsgType::kKcpPayload) ||
         type == static_cast<std::uint8_t>(UvnpMsgType::kQuicPayload);
}

bool UvnpIsDataPrefix(std::span<const std::uint8_t> bytes) noexcept {
  return !bytes.empty() && bytes.front() == kUvnpDataPrefix;
}

Result<std::string> EncodeUvnpDataPacket(UvnpMsgType type, std::span<const std::uint8_t> body) {
  const auto raw_type = static_cast<std::uint8_t>(type);
  if (!UvnpIsDataPayloadType(raw_type)) return Error(UV_EINVAL);
  if (body.empty()) return Error(UV_EINVAL);
  if (kUvnpDataHeaderBytes + body.size() > kUvnpMaxDatagramBytes) return Error(UV_E2BIG);
  std::string out;
  out.reserve(kUvnpDataHeaderBytes + body.size());
  out.push_back(static_cast<char>(kUvnpDataPrefix));
  out.push_back(static_cast<char>(raw_type));
  out.append(reinterpret_cast<const char*>(body.data()), body.size());
  return out;
}

Result<UvnpHeader> ParseUvnpHeader(std::span<const std::uint8_t> bytes) {
  if (bytes.size() < kUvnpHeaderBytes) return Error(UV_EINVAL);
  if (std::memcmp(bytes.data(), kUvnpMagic, sizeof(kUvnpMagic)) != 0) {
    return Error(UV_EINVAL);
  }
  UvnpHeader header;
  header.version = bytes[4];
  header.type = bytes[5];
  header.flags = ReadU16(bytes, 6);
  header.session_id = ReadU64(bytes, 8);
  header.body_len = ReadU32(bytes, 16);
  if (header.version == kUvnpVersionLegacy) {
    if (!ValidV1Type(header.type)) return Error(UV_ENOTSUP);
    if ((header.flags & static_cast<std::uint16_t>(~kP2pMsgKnownFlags)) != 0) {
      return Error(UV_ENOTSUP);
    }
  } else if (header.version == kUvnpVersion2) {
    if (header.type == 0) return Error(UV_EINVAL);
    if ((header.flags & static_cast<std::uint16_t>(~kUvnpFlagKnownMask)) != 0) {
      return Error(UV_ENOTSUP);
    }
    if (!ValidUvnpFlagsForType(header.type, header.flags)) return Error(UV_EINVAL);
  } else {
    return Error(UV_ENOTSUP);
  }
  if (header.body_len > kUvnpMaxDatagramBytes - kUvnpHeaderBytes) return Error(UV_E2BIG);
  if (bytes.size() != kUvnpHeaderBytes + static_cast<std::size_t>(header.body_len)) {
    return Error(UV_EINVAL);
  }
  return header;
}

Result<std::string> EncodeUvnpPacket(UvnpMsgType type, std::uint64_t session_id,
                                     std::uint16_t flags,
                                     std::span<const std::uint8_t> body) {
  const auto raw_type = static_cast<std::uint8_t>(type);
  if (!UvnpIsKnownMsgType(raw_type) || !ValidUvnpFlagsForType(raw_type, flags)) {
    return Error(UV_EINVAL);
  }
  if (body.size() > MaxBodyForType(raw_type)) return Error(UV_E2BIG);
  if (kUvnpHeaderBytes + body.size() > kUvnpMaxDatagramBytes) return Error(UV_E2BIG);
  if (type == UvnpMsgType::kBinder &&
      (kUvnpHeaderBytes + body.size() < kUvnpMinBinderBytes ||
       kUvnpHeaderBytes + body.size() > kUvnpMaxBinderBytes)) {
    return Error(UV_EINVAL);
  }
  std::string out;
  out.reserve(kUvnpHeaderBytes + body.size());
  out.append(reinterpret_cast<const char*>(kUvnpMagic), sizeof(kUvnpMagic));
  out.push_back(static_cast<char>(kUvnpVersion2));
  out.push_back(static_cast<char>(raw_type));
  AppendU16(&out, flags);
  AppendU64(&out, session_id);
  AppendU32(&out, static_cast<std::uint32_t>(body.size()));
  out.append(reinterpret_cast<const char*>(body.data()), body.size());
  return out;
}

Result<std::string> EncodeUvnpBinder(const UvnpBinderMessage& binder) {
  if (!ValidateBinderFields(binder)) return Error(UV_EINVAL);
  std::string body;
  body.reserve(kUvnpBinderBodyBytes);
  AppendU64(&body, binder.txid);
  AppendU64(&body, binder.challenge);
  AppendU32(&body, binder.priority);
  AppendU32(&body, binder.nonce);
  return EncodeUvnpPacket(UvnpMsgType::kBinder, binder.session_id, binder.flags,
                          std::span<const std::uint8_t>(
                              reinterpret_cast<const std::uint8_t*>(body.data()), body.size()));
}

Result<UvnpBinderMessage> DecodeUvnpBinder(std::span<const std::uint8_t> packet) {
  auto hdr = ParseUvnpHeader(packet);
  if (!hdr) return Error(hdr.error());
  if (hdr->version != kUvnpVersion2) return Error(UV_ENOTSUP);
  if (hdr->type != static_cast<std::uint8_t>(UvnpMsgType::kBinder)) return Error(UV_EINVAL);
  if (!ValidateBinderFields({hdr->session_id, hdr->flags, 0, 0, 0, 0})) {
    return Error(UV_EINVAL);
  }
  if (packet.size() < kUvnpMinBinderBytes || packet.size() > kUvnpMaxBinderBytes ||
      hdr->body_len != kUvnpBinderBodyBytes) {
    return Error(UV_EINVAL);
  }
  auto body = packet.subspan(kUvnpHeaderBytes);
  UvnpBinderMessage binder;
  binder.session_id = hdr->session_id;
  binder.flags = hdr->flags;
  binder.txid = ReadU64(body, 0);
  binder.challenge = ReadU64(body, 8);
  binder.priority = ReadU32(body, 16);
  binder.nonce = ReadU32(body, 20);
  return binder;
}

Result<std::string> EncodeUvnpProbe(const UvnpProbeMessage& probe,
                                    std::span<const std::uint8_t> mac) {
  if (!ValidateProbeFields(probe)) return Error(UV_EINVAL);
  // PMTU probe payload is bounded conservatively; the whole packet stays <=1200.
  if (probe.payload.size() > kUvnpMaxProbeBytes - kUvnpHeaderBytes - kUvnpProbeFixedBytes -
                               kUvnpProbeMacBytes) {
    return Error(UV_E2BIG);
  }
  if (!mac.empty() && mac.size() != kUvnpProbeMacBytes) return Error(UV_EINVAL);
  std::uint16_t flags = probe.flags;
  if (!mac.empty()) flags = static_cast<std::uint16_t>(flags | kUvnpFlagAuthenticated);
  if ((flags & kUvnpFlagAuthenticated) != 0 && mac.empty()) return Error(UV_EINVAL);
  const std::size_t total = kUvnpHeaderBytes + kUvnpProbeFixedBytes + probe.payload.size() +
                            (mac.empty() ? 0 : kUvnpProbeMacBytes);
  if (total > kUvnpMaxProbeBytes) return Error(UV_E2BIG);
  if (probe.payload.size() > 0xFFFFu) return Error(UV_E2BIG);

  std::string body;
  body.reserve(kUvnpProbeFixedBytes + probe.payload.size() + mac.size());
  AppendU32(&body, probe.path_id);
  AppendU64(&body, probe.txid);
  AppendU64(&body, probe.challenge);
  AppendU32(&body, probe.priority);
  AppendU32(&body, probe.ttl_ms);
  AppendU32(&body, probe.seq);
  AppendU16(&body, static_cast<std::uint16_t>(probe.payload.size()));
  AppendU16(&body, 0);
  AppendU32(&body, probe.sent_ms);
  body.append(probe.payload);
  if (!mac.empty()) {
    body.append(reinterpret_cast<const char*>(mac.data()), mac.size());
  }
  return EncodeUvnpPacket(UvnpMsgType::kProbePing, probe.session_id, flags,
                          std::span<const std::uint8_t>(
                              reinterpret_cast<const std::uint8_t*>(body.data()), body.size()));
}

Result<UvnpProbeMessage> DecodeUvnpProbe(std::span<const std::uint8_t> packet) {
  auto hdr = ParseUvnpHeader(packet);
  if (!hdr) return Error(hdr.error());
  if (hdr->version != kUvnpVersion2) return Error(UV_ENOTSUP);
  if (hdr->type != static_cast<std::uint8_t>(UvnpMsgType::kProbePing)) return Error(UV_EINVAL);
  if (packet.size() > kUvnpMaxProbeBytes) return Error(UV_E2BIG);
  if (hdr->body_len < kUvnpProbeFixedBytes) return Error(UV_EINVAL);
  const auto body = packet.subspan(kUvnpHeaderBytes);
  const std::size_t payload_len = ReadU16(body, 32);
  const std::size_t mac_len = (hdr->flags & kUvnpFlagAuthenticated) ? kUvnpProbeMacBytes : 0;
  if (static_cast<std::size_t>(hdr->body_len) !=
      kUvnpProbeFixedBytes + payload_len + mac_len) {
    return Error(UV_EINVAL);
  }
  UvnpProbeMessage probe;
  probe.session_id = hdr->session_id;
  probe.flags = hdr->flags;
  probe.path_id = ReadU32(body, 0);
  probe.txid = ReadU64(body, 4);
  probe.challenge = ReadU64(body, 12);
  probe.priority = ReadU32(body, 20);
  probe.ttl_ms = ReadU32(body, 24);
  probe.seq = ReadU32(body, 28);
  probe.sent_ms = ReadU32(body, 36);
  probe.payload.assign(reinterpret_cast<const char*>(body.data() + kUvnpProbeFixedBytes),
                       payload_len);
  if (mac_len != 0) {
    std::memcpy(probe.mac.data(),
                body.data() + kUvnpProbeFixedBytes + payload_len, kUvnpProbeMacBytes);
    probe.has_mac = true;
  }
  return probe;
}

Result<std::span<const std::uint8_t>> UvnpProbeMacInput(
    std::span<const std::uint8_t> packet) noexcept {
  if (packet.size() < kUvnpHeaderBytes + kUvnpProbeFixedBytes) return Error(UV_EINVAL);
  if (std::memcmp(packet.data(), kUvnpMagic, sizeof(kUvnpMagic)) != 0) {
    return Error(UV_EINVAL);
  }
  if (packet[4] != kUvnpVersion2 ||
      packet[5] != static_cast<std::uint8_t>(UvnpMsgType::kProbePing)) {
    return Error(UV_EINVAL);
  }
  const std::uint16_t flags = ReadU16(packet, 6);
  if ((flags & kUvnpFlagAuthenticated) == 0) return packet;
  if (packet.size() < kUvnpHeaderBytes + kUvnpProbeFixedBytes + kUvnpProbeMacBytes) {
    return Error(UV_EINVAL);
  }
  return packet.first(packet.size() - kUvnpProbeMacBytes);
}

#if defined(UVPP_HAS_P2P_PROTOBUF_WIRE) && UVPP_HAS_P2P_PROTOBUF_WIRE

namespace {

Result<void> WriteEndpointMessage(ProtoWriter* parent, std::uint32_t field, const Endpoint& ep) {
  if (!ep.valid()) return Error(UV_EINVAL);
  const int family = ep.family();
  ProtoWriter inner(64);
  const std::uint32_t plan_family = family == AF_INET ? 4u : (family == AF_INET6 ? 6u : 0u);
  if (plan_family == 0) return Error(UV_EINVAL);
  auto w = inner.WriteVarint(1, plan_family);
  if (!w) return w;
  w = inner.WriteVarint(2, ep.port());
  if (!w) return w;
  const sockaddr* raw = ep.raw();
  std::uint8_t addr[16]{};
  std::size_t addr_len = 0;
  if (family == AF_INET) {
    const auto* sin = reinterpret_cast<const sockaddr_in*>(raw);
    std::memcpy(addr, &sin->sin_addr, 4);
    addr_len = 4;
  } else {
    const auto* sin6 = reinterpret_cast<const sockaddr_in6*>(raw);
    std::memcpy(addr, &sin6->sin6_addr, 16);
    addr_len = 16;
  }
  w = inner.WriteBytes(3, std::span<const std::uint8_t>(addr, addr_len));
  if (!w) return w;
  auto bytes = inner.bytes();
  return parent->WriteBytes(field, std::span<const std::uint8_t>(
                                      reinterpret_cast<const std::uint8_t*>(bytes.data()),
                                      bytes.size()));
}

Result<Endpoint> ReadEndpointMessage(std::span<const std::uint8_t> bytes, bool critical) {
  ProtoReader reader(bytes);
  std::uint32_t family = 0;
  std::uint32_t port = 0;
  std::uint8_t addr[16]{};
  std::size_t addr_len = 0;
  bool has_port = false;
  for (;;) {
    std::uint32_t field = 0;
    ProtoWireType type{};
    auto tag = reader.ReadTag(&field, &type);
    if (IsError(tag, UV_EOF)) break;
    if (!tag) return Error(tag.error());
    if (field == 1 && type == ProtoWireType::kVarint) {
      auto v = reader.ReadVarint();
      if (!v) return Error(v.error());
      if (*v > 6) return Error(UV_EINVAL);
      family = static_cast<std::uint32_t>(*v);
    } else if (field == 2 && type == ProtoWireType::kVarint) {
      auto v = reader.ReadVarint();
      if (!v) return Error(v.error());
      if (*v > 0xFFFFu) return Error(UV_EINVAL);
      port = static_cast<std::uint32_t>(*v);
      has_port = true;
    } else if (field == 3 && type == ProtoWireType::kLengthDelimited) {
      auto b = reader.ReadBytes();
      if (!b) return Error(b.error());
      if (b->size() != 4 && b->size() != 16) return Error(UV_EINVAL);
      addr_len = b->size();
      std::memcpy(addr, b->data(), addr_len);
    } else if (field == 4 && type == ProtoWireType::kLengthDelimited) {
      auto b = reader.ReadBytes();
      if (!b) return Error(b.error());
      (void)b;  // host text is informational; numeric addr is authoritative.
    } else {
      if (critical) return Error(UV_ENOTSUP);
      auto skip = reader.SkipField(type);
      if (!skip) return Error(skip.error());
    }
  }
  if ((family == 4 && addr_len != 4) || (family == 6 && addr_len != 16)) {
    return Error(UV_EINVAL);
  }
  if (family == 0) return Error(UV_EINVAL);
  if (!has_port || port > 0xFFFFu) return Error(UV_EINVAL);
  char text[64]{};
  int rc = uv_inet_ntop(family == 4 ? AF_INET : AF_INET6, addr, text, sizeof(text));
  if (rc != 0) return Error(rc);
  Endpoint ep;
  if (family == 4) {
    rc = Endpoint::ParseIpv4(text, static_cast<unsigned short>(port), &ep);
  } else {
    rc = Endpoint::ParseIpv6(text, static_cast<unsigned short>(port), &ep);
  }
  if (rc != 0 || !ep.valid()) return Error(rc != 0 ? rc : UV_EINVAL);
  return ep;
}

std::uint32_t SecurityBit(P2pSecurityMode s) noexcept {
  const auto raw = static_cast<std::uint8_t>(s);
  return raw >= 1 && raw <= 4 ? (1u << (raw - 1)) : 0u;
}

std::uint32_t CapabilityDataModeMask(const P2pCapability& cap) noexcept {
  switch (cap.transport) {
    case P2pTransport::kQuic:
      if (cap.security == P2pSecurityMode::kTransportNative) return kP2pModeBitQuicCipher;
      return 0;
    case P2pTransport::kKcp:
      if (cap.security == P2pSecurityMode::kAead) {
        return cap.supports_fec ? kP2pModeBitKcpCipherFec : kP2pModeBitKcpCipher;
      }
      return 0;
    case P2pTransport::kTcp:
      if (cap.security == P2pSecurityMode::kTransportNative) return kP2pModeBitTcpDirect;
      return 0;
  }
  return 0;
}

Result<void> WriteCapabilityMessage(ProtoWriter* parent, std::uint32_t field,
                                    const P2pCapability& cap) {
  if (static_cast<std::uint8_t>(cap.transport) < 1 ||
      static_cast<std::uint8_t>(cap.transport) > 3) {
    return Error(UV_EINVAL);
  }
  const auto sec = static_cast<std::uint8_t>(cap.security);
  if (sec < 1 || sec > 4) return Error(UV_EINVAL);
  ProtoWriter inner(64);
  auto w = inner.WriteVarint(1, CapabilityDataModeMask(cap));
  if (!w) return w;
  w = inner.WriteVarint(2, SecurityBit(cap.security));
  if (!w) return w;
  w = inner.WriteVarint(3, cap.supports_migration ? 1 : 0);
  if (!w) return w;
  w = inner.WriteVarint(4, cap.supports_relay ? 1 : 0);
  if (!w) return w;
  w = inner.WriteVarint(5, cap.supports_fec ? 1 : 0);
  if (!w) return w;
  w = inner.WriteVarint(6, cap.preference);
  if (!w) return w;
  w = inner.WriteVarint(7, kUvnpVersion2);
  if (!w) return w;
  // Explicit per-entry extensions keep the pair mapping lossless.
  w = inner.WriteVarint(8, static_cast<std::uint8_t>(cap.transport));
  if (!w) return w;
  w = inner.WriteVarint(9, sec);
  if (!w) return w;
  auto bytes = inner.bytes();
  return parent->WriteBytes(field, std::span<const std::uint8_t>(
                                      reinterpret_cast<const std::uint8_t*>(bytes.data()),
                                      bytes.size()));
}

P2pTransport TransportFromDataModeMask(std::uint32_t mask) noexcept {
  if (mask & kP2pModeBitTcpDirect) return P2pTransport::kTcp;
  if (mask & (kP2pModeBitKcpCipherFec | kP2pModeBitKcpCipher)) return P2pTransport::kKcp;
  if (mask & kP2pModeBitQuicCipher) return P2pTransport::kQuic;
  return P2pTransport::kKcp;
}

Result<P2pCapability> ReadCapabilityMessage(std::span<const std::uint8_t> bytes, bool critical) {
  ProtoReader reader(bytes);
  P2pCapability cap;
  std::uint32_t data_mode_mask = 0;
  std::uint32_t security_mask = 0;
  std::uint32_t transport_ext = 0;
  std::uint32_t security_ext = 0;
  for (;;) {
    std::uint32_t field = 0;
    ProtoWireType type{};
    auto tag = reader.ReadTag(&field, &type);
    if (IsError(tag, UV_EOF)) break;
    if (!tag) return Error(tag.error());
    if (type != ProtoWireType::kVarint) {
      if (critical) return Error(UV_ENOTSUP);
      auto skip = reader.SkipField(type);
      if (!skip) return Error(skip.error());
      continue;
    }
    auto v = reader.ReadVarint();
    if (!v) return Error(v.error());
    switch (field) {
      case 1:
        data_mode_mask = static_cast<std::uint32_t>(*v);
        break;
      case 2:
        security_mask = static_cast<std::uint32_t>(*v);
        break;
      case 3:
        cap.supports_migration = *v != 0;
        break;
      case 4:
        cap.supports_relay = *v != 0;
        break;
      case 5:
        cap.supports_fec = *v != 0;
        break;
      case 6:
        if (*v > 255) return Error(UV_EINVAL);
        cap.preference = static_cast<std::uint8_t>(*v);
        break;
      case 7:
        break;  // protocol_version: informational for this layer
      case 8:
        if (*v > 3 || *v == 0) return Error(UV_EINVAL);
        transport_ext = static_cast<std::uint32_t>(*v);
        break;
      case 9:
        if (*v > 4 || *v == 0) return Error(UV_EINVAL);
        security_ext = static_cast<std::uint32_t>(*v);
        break;
      default:
        if (critical) return Error(UV_ENOTSUP);
        break;
    }
  }
  if (transport_ext != 0) {
    cap.transport = static_cast<P2pTransport>(transport_ext);
  } else {
    if (data_mode_mask == 0) return Error(UV_EINVAL);
    cap.transport = TransportFromDataModeMask(data_mode_mask);
  }
  if (security_ext != 0) {
    cap.security = static_cast<P2pSecurityMode>(security_ext);
  } else {
    int bit = -1;
    for (int i = 0; i < 4; ++i) {
      if ((security_mask & (1u << i)) != 0) {
        if (bit != -1) return Error(UV_EINVAL);
        bit = i;
      }
    }
    if (bit < 0) return Error(UV_EINVAL);
    cap.security = static_cast<P2pSecurityMode>(bit + 1);
  }
  if (data_mode_mask & ~static_cast<std::uint32_t>(0xFF)) return Error(UV_EINVAL);
  return cap;
}

Result<void> WriteCandidateMessage(ProtoWriter* parent, std::uint32_t field,
                                   const P2pCandidate& candidate) {
  if (candidate.id == 0 || !candidate.endpoint.valid()) return Error(UV_EINVAL);
  const std::uint8_t known_transports =
      P2pTransportBit(P2pTransport::kKcp) | P2pTransportBit(P2pTransport::kQuic) |
      P2pTransportBit(P2pTransport::kTcp);
  if (candidate.transport_mask == 0 ||
      (candidate.transport_mask & static_cast<std::uint8_t>(~known_transports)) != 0) {
    return Error(UV_EINVAL);
  }
  const auto reach = static_cast<std::uint8_t>(candidate.reachability);
  if (reach < 1 || reach > 4) return Error(UV_EINVAL);
  ProtoWriter inner(128);
  auto w = inner.WriteVarint(1, candidate.id);
  if (!w) return w;
  w = WriteEndpointMessage(&inner, 2, candidate.endpoint);
  if (!w) return w;
  w = inner.WriteVarint(3, candidate.priority);
  if (!w) return w;
  w = inner.WriteVarint(4, candidate.transport_mask);
  if (!w) return w;
  w = inner.WriteVarint(5, reach);
  if (!w) return w;
  w = inner.WriteVarint(6, candidate.direct_public ? 1 : 0);
  if (!w) return w;
  w = inner.WriteVarint(7, candidate.relay_cost);
  if (!w) return w;
  w = inner.WriteVarint(8, candidate.latency_ms);
  if (!w) return w;
  w = inner.WriteVarint(9, candidate.loss_permille);
  if (!w) return w;
  auto bytes = inner.bytes();
  return parent->WriteBytes(field, std::span<const std::uint8_t>(
                                      reinterpret_cast<const std::uint8_t*>(bytes.data()),
                                      bytes.size()));
}

Result<P2pCandidate> ReadCandidateMessage(std::span<const std::uint8_t> bytes, bool critical) {
  ProtoReader reader(bytes);
  P2pCandidate c;
  bool has_endpoint = false;
  for (;;) {
    std::uint32_t field = 0;
    ProtoWireType type{};
    auto tag = reader.ReadTag(&field, &type);
    if (IsError(tag, UV_EOF)) break;
    if (!tag) return Error(tag.error());
    if (field == 2 && type == ProtoWireType::kLengthDelimited) {
      auto b = reader.ReadBytes();
      if (!b) return Error(b.error());
      auto ep = ReadEndpointMessage(*b, critical);
      if (!ep) return Error(ep.error());
      c.endpoint = *ep;
      has_endpoint = true;
      continue;
    }
    if (type == ProtoWireType::kVarint) {
      auto v = reader.ReadVarint();
      if (!v) return Error(v.error());
      switch (field) {
        case 1:
          if (*v == 0 || *v > 0xFFFFu) return Error(UV_EINVAL);
          c.id = static_cast<std::uint16_t>(*v);
          break;
        case 3:
          if (*v > 0xFFFFFFFFu) return Error(UV_EINVAL);
          c.priority = static_cast<std::uint32_t>(*v);
          break;
        case 4:
          if (*v > 0xFFu) return Error(UV_EINVAL);
          c.transport_mask = static_cast<std::uint8_t>(*v);
          break;
        case 5:
          if (*v < 1 || *v > 4) return Error(UV_EINVAL);
          c.reachability = static_cast<P2pReachability>(*v);
          break;
        case 6:
          c.direct_public = *v != 0;
          break;
        case 7:
          if (*v > 0xFFFFu) return Error(UV_EINVAL);
          c.relay_cost = static_cast<std::uint16_t>(*v);
          break;
        case 8:
          if (*v > 0xFFFFu) return Error(UV_EINVAL);
          c.latency_ms = static_cast<std::uint16_t>(*v);
          break;
        case 9:
          if (*v > 0xFFFFu) return Error(UV_EINVAL);
          c.loss_permille = static_cast<std::uint16_t>(*v);
          break;
        default:
          if (critical) return Error(UV_ENOTSUP);
          break;
      }
    } else {
      if (critical) return Error(UV_ENOTSUP);
      auto skip = reader.SkipField(type);
      if (!skip) return Error(skip.error());
    }
  }
  if (c.id == 0 || !has_endpoint || c.transport_mask == 0) return Error(UV_EINVAL);
  const std::uint8_t known_transports =
      P2pTransportBit(P2pTransport::kKcp) | P2pTransportBit(P2pTransport::kQuic) |
      P2pTransportBit(P2pTransport::kTcp);
  if ((c.transport_mask & static_cast<std::uint8_t>(~known_transports)) != 0) {
    return Error(UV_EINVAL);
  }
  return c;
}

Result<void> ValidateTlvs(const std::vector<P2pTlv>& tlvs) {
  if (tlvs.size() > kP2pMaxExtraTlvs) return Error(UV_E2BIG);
  for (const auto& tlv : tlvs) {
    if (tlv.value.size() > kP2pMaxTlvValue) return Error(UV_E2BIG);
    if ((tlv.flags & kP2pTlvFlagCritical) != 0) return Error(UV_ENOTSUP);
  }
  return Result<void>{};
}

std::string EncodeTlvBlob(const std::vector<P2pTlv>& tlvs) {
  std::vector<P2pTlv> sorted = tlvs;
  std::sort(sorted.begin(), sorted.end(), [](const P2pTlv& a, const P2pTlv& b) {
    return std::tie(a.id, a.flags, a.value) < std::tie(b.id, b.flags, b.value);
  });
  std::string out;
  AppendU16(&out, static_cast<std::uint16_t>(sorted.size()));
  for (const auto& tlv : sorted) {
    AppendU16(&out, tlv.id);
    AppendU16(&out, tlv.flags);
    AppendU16(&out, static_cast<std::uint16_t>(tlv.value.size()));
    out.append(tlv.value);
  }
  return out;
}

Result<void> DecodeTlvBlob(std::span<const std::uint8_t> bytes, std::vector<P2pTlv>* out) {
  out->clear();
  if (bytes.empty()) return Result<void>{};
  if (bytes.size() < 2) return Error(UV_EINVAL);
  std::size_t pos = 0;
  const std::uint16_t count = ReadU16(bytes, pos);
  pos += 2;
  if (count > kP2pMaxExtraTlvs) return Error(UV_E2BIG);
  out->reserve(count);
  for (std::uint16_t i = 0; i < count; ++i) {
    if (pos + 6 > bytes.size()) return Error(UV_EINVAL);
    P2pTlv tlv;
    tlv.id = ReadU16(bytes, pos);
    tlv.flags = ReadU16(bytes, pos + 2);
    const std::uint16_t len = ReadU16(bytes, pos + 4);
    pos += 6;
    if (len > kP2pMaxTlvValue) return Error(UV_E2BIG);
    if (pos + len > bytes.size()) return Error(UV_EINVAL);
    tlv.value.assign(reinterpret_cast<const char*>(bytes.data() + pos), len);
    pos += len;
    if ((tlv.flags & kP2pTlvFlagCritical) != 0) return Error(UV_ENOTSUP);
    out->push_back(std::move(tlv));
  }
  if (pos != bytes.size()) return Error(UV_EINVAL);
  return Result<void>{};
}

Result<P2pCandidate> ReadCandidateFrom(ProtoReader* reader, ProtoWireType type, bool critical) {
  if (type != ProtoWireType::kLengthDelimited) return Error(UV_EINVAL);
  auto b = reader->ReadBytes();
  if (!b) return Error(b.error());
  return ReadCandidateMessage(*b, critical);
}

Result<void> WriteFlagsExtension(ProtoWriter* w, std::uint16_t msg_flags) {
  return w->WriteVarint(11, msg_flags);
}

Result<std::vector<std::uint16_t>> ReadPackedU16(ProtoReader* reader, ProtoWireType type,
                                                 bool tolerant) {
  std::vector<std::uint16_t> out;
  if (type == ProtoWireType::kVarint) {
    auto v = reader->ReadVarint();
    if (!v) return Error(v.error());
    if (*v > 0xFFFFu) return Error(UV_EINVAL);
    out.push_back(static_cast<std::uint16_t>(*v));
    return out;
  }
  if (type != ProtoWireType::kLengthDelimited) return Error(UV_EINVAL);
  auto b = reader->ReadBytes();
  if (!b) return Error(b.error());
  ProtoReader inner(*b);
  while (!inner.empty()) {
    auto v = inner.ReadVarint();
    if (!v) return Error(v.error());
    if (*v > 0xFFFFu) return Error(UV_EINVAL);
    if (out.size() >= kP2pMaxCandidates) return Error(tolerant ? UV_EOVERFLOW : UV_E2BIG);
    out.push_back(static_cast<std::uint16_t>(*v));
  }
  return out;
}

Result<void> WriteOfferMessage(ProtoWriter* w, const P2pOffer& offer, bool critical) {
  (void)critical;
  if (offer.session_id == 0 || offer.local_peer_id.size() > 256 ||
      offer.signaling_ticket.size() > 2048 || offer.key_share.size() > 256 ||
      offer.capabilities.size > kP2pMaxCapabilities ||
      offer.candidates.size() > kP2pMaxCandidates) {
    return Error(UV_EINVAL);
  }
  auto r = ValidateTlvs(offer.extra_tlvs);
  if (!r) return r;
  // Fields are written in ascending field-number order for canonical encoding.
  auto x = w->WriteVarint(1, offer.session_id);
  if (!x) return x;
  x = w->WriteVarint(2, offer.nonce);
  if (!x) return x;
  x = w->WriteBytes(3, std::span<const std::uint8_t>(
                           reinterpret_cast<const std::uint8_t*>(offer.key_share.data()),
                           offer.key_share.size()));
  if (!x) return x;
  x = w->WriteString(4, offer.local_peer_id);
  if (!x) return x;
  x = w->WriteString(5, offer.signaling_ticket);
  if (!x) return x;
  for (std::size_t i = 0; i < offer.capabilities.size; ++i) {
    x = WriteCapabilityMessage(w, 6, offer.capabilities.items[i]);
    if (!x) return x;
  }
  for (const auto& c : offer.candidates) {
    x = WriteCandidateMessage(w, 7, c);
    if (!x) return x;
  }
  x = w->WriteVarint(8, offer.preferred_order);
  if (!x) return x;
  x = w->WriteVarint(9, offer.expires_ms);
  if (!x) return x;
  x = w->WriteVarint(10, offer.tie_breaker);
  if (!x) return x;
  x = WriteFlagsExtension(w, offer.flags);
  if (!x) return x;
  x = w->WriteVarint(12, offer.modes);
  if (!x) return x;
  const std::string tlv_blob = EncodeTlvBlob(offer.extra_tlvs);
  x = w->WriteBytes(13, std::span<const std::uint8_t>(
                            reinterpret_cast<const std::uint8_t*>(tlv_blob.data()),
                            tlv_blob.size()));
  if (!x) return x;
  x = w->WriteVarint(14, offer.version);
  return x;
}

Result<P2pOffer> ReadOfferMessage(std::span<const std::uint8_t> bytes, std::uint64_t session,
                                  bool critical) {
  ProtoReader reader(bytes);
  P2pOffer offer;
  offer.version = kUvnpVersion2;
  offer.session_id = session;
  for (;;) {
    std::uint32_t field = 0;
    ProtoWireType type{};
    auto tag = reader.ReadTag(&field, &type);
    if (IsError(tag, UV_EOF)) break;
    if (!tag) return Error(tag.error());
    if (field == 6) {
      if (type != ProtoWireType::kLengthDelimited) return Error(UV_EINVAL);
      auto b = reader.ReadBytes();
      if (!b) return Error(b.error());
      auto cap = ReadCapabilityMessage(*b, critical);
      if (!cap) return Error(cap.error());
      auto add = offer.capabilities.Add(*cap);
      if (!add && add.error() != UV_EEXIST) return Error(add.error());
      continue;
    }
    if (field == 7) {
      auto c = ReadCandidateFrom(&reader, type, critical);
      if (!c) return Error(c.error());
      if (offer.candidates.size() >= kP2pMaxCandidates) return Error(UV_E2BIG);
      offer.candidates.push_back(std::move(*c));
      continue;
    }
    if (field == 3 && type == ProtoWireType::kLengthDelimited) {
      auto b = reader.ReadBytes();
      if (!b) return Error(b.error());
      if (b->size() > 256) return Error(UV_E2BIG);
      offer.key_share.assign(reinterpret_cast<const char*>(b->data()), b->size());
      continue;
    }
    if (field == 13 && type == ProtoWireType::kLengthDelimited) {
      auto b = reader.ReadBytes();
      if (!b) return Error(b.error());
      auto d = DecodeTlvBlob(*b, &offer.extra_tlvs);
      if (!d) return Error(d.error());
      continue;
    }
    if (field == 4 && type == ProtoWireType::kLengthDelimited) {
      auto b = reader.ReadBytes();
      if (!b) return Error(b.error());
      if (b->size() > 256) return Error(UV_E2BIG);
      offer.local_peer_id.assign(reinterpret_cast<const char*>(b->data()), b->size());
      continue;
    }
    if (field == 5 && type == ProtoWireType::kLengthDelimited) {
      auto b = reader.ReadBytes();
      if (!b) return Error(b.error());
      if (b->size() > 2048) return Error(UV_E2BIG);
      offer.signaling_ticket.assign(reinterpret_cast<const char*>(b->data()), b->size());
      continue;
    }
    if (type == ProtoWireType::kVarint) {
      auto v = reader.ReadVarint();
      if (!v) return Error(v.error());
      switch (field) {
        case 1:
          if (*v == 0) return Error(UV_EINVAL);
          if (offer.session_id != 0 && offer.session_id != *v) return Error(UV_EINVAL);
          offer.session_id = *v;
          break;
        case 2:
          offer.nonce = *v;
          break;
        case 8:
          if (*v > 0xFFFFFFFFu) return Error(UV_EINVAL);
          offer.preferred_order = static_cast<std::uint32_t>(*v);
          break;
        case 9:
          offer.expires_ms = *v;
          break;
        case 10:
          if (*v > 0xFFu) return Error(UV_EINVAL);
          offer.tie_breaker = static_cast<std::uint8_t>(*v);
          break;
        case 11:
          if (*v > kP2pMsgKnownFlags) return Error(UV_ENOTSUP);
          offer.flags = static_cast<std::uint16_t>(*v);
          break;
        case 12:
          if (*v > 0xFFu) return Error(UV_EINVAL);
          offer.modes = static_cast<std::uint8_t>(*v);
          break;
        case 14:
          if (*v > 2 || *v == 0) return Error(UV_EINVAL);
          offer.version = static_cast<std::uint8_t>(*v);
          break;
        default:
          if (critical) return Error(UV_ENOTSUP);
          break;
      }
    } else {
      if (critical) return Error(UV_ENOTSUP);
      auto skip = reader.SkipField(type);
      if (!skip) return Error(skip.error());
    }
  }
  if (offer.session_id == 0) return Error(UV_EINVAL);
  return offer;
}

Result<void> WriteAnswerMessage(ProtoWriter* w, const P2pAnswer& answer) {
  if (answer.session_id == 0 || answer.local_peer_id.size() > 256 ||
      answer.key_share.size() > 256 || answer.capabilities.size > kP2pMaxCapabilities ||
      answer.candidates.size() > kP2pMaxCandidates ||
      answer.accepted_candidate_ids.size() > kP2pMaxCandidates) {
    return Error(UV_EINVAL);
  }
  auto r = ValidateTlvs(answer.extra_tlvs);
  if (!r) return r;
  auto x = w->WriteVarint(1, answer.session_id);
  if (!x) return x;
  x = w->WriteVarint(2, answer.nonce);
  if (!x) return x;
  x = w->WriteBytes(3, std::span<const std::uint8_t>(
                           reinterpret_cast<const std::uint8_t*>(answer.key_share.data()),
                           answer.key_share.size()));
  if (!x) return x;
  for (std::size_t i = 0; i < answer.capabilities.size; ++i) {
    x = WriteCapabilityMessage(w, 4, answer.capabilities.items[i]);
    if (!x) return x;
  }
  for (const auto& c : answer.candidates) {
    x = WriteCandidateMessage(w, 5, c);
    if (!x) return x;
  }
  for (std::uint16_t id : answer.accepted_candidate_ids) {
    x = w->WriteVarint(6, id);
    if (!x) return x;
  }
  x = w->WriteVarint(7, static_cast<std::uint64_t>(static_cast<std::uint32_t>(answer.error_code)));
  if (!x) return x;
  x = w->WriteVarint(8, answer.modes);
  if (!x) return x;
  x = w->WriteString(9, answer.local_peer_id);
  if (!x) return x;
  x = w->WriteVarint(10, answer.flags);
  if (!x) return x;
  const std::string tlv_blob = EncodeTlvBlob(answer.extra_tlvs);
  x = w->WriteBytes(11, std::span<const std::uint8_t>(
                             reinterpret_cast<const std::uint8_t*>(tlv_blob.data()),
                             tlv_blob.size()));
  if (!x) return x;
  x = w->WriteVarint(12, answer.version);
  return x;
}

Result<P2pAnswer> ReadAnswerMessage(std::span<const std::uint8_t> bytes, std::uint64_t session,
                                    bool critical) {
  ProtoReader reader(bytes);
  P2pAnswer answer;
  answer.version = kUvnpVersion2;
  answer.session_id = session;
  for (;;) {
    std::uint32_t field = 0;
    ProtoWireType type{};
    auto tag = reader.ReadTag(&field, &type);
    if (IsError(tag, UV_EOF)) break;
    if (!tag) return Error(tag.error());
    if (field == 4) {
      if (type != ProtoWireType::kLengthDelimited) return Error(UV_EINVAL);
      auto b = reader.ReadBytes();
      if (!b) return Error(b.error());
      auto cap = ReadCapabilityMessage(*b, critical);
      if (!cap) return Error(cap.error());
      auto add = answer.capabilities.Add(*cap);
      if (!add && add.error() != UV_EEXIST) return Error(add.error());
      continue;
    }
    if (field == 5) {
      auto c = ReadCandidateFrom(&reader, type, critical);
      if (!c) return Error(c.error());
      if (answer.candidates.size() >= kP2pMaxCandidates) return Error(UV_E2BIG);
      answer.candidates.push_back(std::move(*c));
      continue;
    }
    if (field == 6) {
      auto ids = ReadPackedU16(&reader, type, false);
      if (!ids) return Error(ids.error());
      for (std::uint16_t id : *ids) {
        if (id == 0) return Error(UV_EINVAL);
        if (answer.accepted_candidate_ids.size() >= kP2pMaxCandidates) return Error(UV_E2BIG);
        answer.accepted_candidate_ids.push_back(id);
      }
      continue;
    }
    if (field == 3 && type == ProtoWireType::kLengthDelimited) {
      auto b = reader.ReadBytes();
      if (!b) return Error(b.error());
      if (b->size() > 256) return Error(UV_E2BIG);
      answer.key_share.assign(reinterpret_cast<const char*>(b->data()), b->size());
      continue;
    }
    if (field == 9 && type == ProtoWireType::kLengthDelimited) {
      auto b = reader.ReadBytes();
      if (!b) return Error(b.error());
      if (b->size() > 256) return Error(UV_E2BIG);
      answer.local_peer_id.assign(reinterpret_cast<const char*>(b->data()), b->size());
      continue;
    }
    if (field == 11 && type == ProtoWireType::kLengthDelimited) {
      auto b = reader.ReadBytes();
      if (!b) return Error(b.error());
      auto d = DecodeTlvBlob(*b, &answer.extra_tlvs);
      if (!d) return Error(d.error());
      continue;
    }
    if (type == ProtoWireType::kVarint) {
      auto v = reader.ReadVarint();
      if (!v) return Error(v.error());
      switch (field) {
        case 1:
          if (*v == 0) return Error(UV_EINVAL);
          if (answer.session_id != 0 && answer.session_id != *v) return Error(UV_EINVAL);
          answer.session_id = *v;
          break;
        case 2:
          answer.nonce = *v;
          break;
        case 7:
          answer.error_code = static_cast<std::int32_t>(static_cast<std::uint32_t>(*v));
          break;
        case 8:
          if (*v > 0xFFu) return Error(UV_EINVAL);
          answer.modes = static_cast<std::uint8_t>(*v);
          break;
        case 10:
          if (*v > kP2pMsgKnownFlags) return Error(UV_ENOTSUP);
          answer.flags = static_cast<std::uint16_t>(*v);
          break;
        case 12:
          if (*v > 2 || *v == 0) return Error(UV_EINVAL);
          answer.version = static_cast<std::uint8_t>(*v);
          break;
        default:
          if (critical) return Error(UV_ENOTSUP);
          break;
      }
    } else {
      if (critical) return Error(UV_ENOTSUP);
      auto skip = reader.SkipField(type);
      if (!skip) return Error(skip.error());
    }
  }
  if (answer.session_id == 0) return Error(UV_EINVAL);
  return answer;
}

Result<void> WriteCandidateSignalMessage(ProtoWriter* w, const P2pCandidateSignal& signal) {
  if (signal.session_id == 0) return Error(UV_EINVAL);
  auto r = ValidateTlvs(signal.extra_tlvs);
  if (!r) return r;
  auto x = WriteCandidateMessage(w, 1, signal.candidate);
  if (!x) return x;
  x = WriteFlagsExtension(w, signal.flags);
  if (!x) return x;
  const std::string tlv_blob = EncodeTlvBlob(signal.extra_tlvs);
  x = w->WriteBytes(12, std::span<const std::uint8_t>(
                            reinterpret_cast<const std::uint8_t*>(tlv_blob.data()),
                            tlv_blob.size()));
  if (!x) return x;
  x = w->WriteVarint(13, signal.version);
  return x;
}

Result<P2pCandidateSignal> ReadCandidateSignalMessage(std::span<const std::uint8_t> bytes,
                                                        std::uint64_t session, bool critical) {
  ProtoReader reader(bytes);
  P2pCandidateSignal signal;
  signal.version = kUvnpVersion2;
  signal.session_id = session;
  bool has_candidate = false;
  for (;;) {
    std::uint32_t field = 0;
    ProtoWireType type{};
    auto tag = reader.ReadTag(&field, &type);
    if (IsError(tag, UV_EOF)) break;
    if (!tag) return Error(tag.error());
    if (field == 1) {
      auto c = ReadCandidateFrom(&reader, type, critical);
      if (!c) return Error(c.error());
      signal.candidate = *c;
      has_candidate = true;
      continue;
    }
    if (field == 12 && type == ProtoWireType::kLengthDelimited) {
      auto b = reader.ReadBytes();
      if (!b) return Error(b.error());
      auto d = DecodeTlvBlob(*b, &signal.extra_tlvs);
      if (!d) return Error(d.error());
      continue;
    }
    if (type == ProtoWireType::kVarint) {
      auto v = reader.ReadVarint();
      if (!v) return Error(v.error());
      switch (field) {
        case 11:
          if (*v > kP2pMsgKnownFlags) return Error(UV_ENOTSUP);
          signal.flags = static_cast<std::uint16_t>(*v);
          break;
        case 13:
          if (*v > 2 || *v == 0) return Error(UV_EINVAL);
          signal.version = static_cast<std::uint8_t>(*v);
          break;
        default:
          if (critical) return Error(UV_ENOTSUP);
          break;
      }
    } else {
      if (critical) return Error(UV_ENOTSUP);
      auto skip = reader.SkipField(type);
      if (!skip) return Error(skip.error());
    }
  }
  if (!has_candidate || signal.session_id == 0) return Error(UV_EINVAL);
  return signal;
}

Result<void> WriteSelectMessage(ProtoWriter* w, const P2pSelect& select) {
  if (select.session_id == 0) return Error(UV_EINVAL);
  auto r = ValidateTlvs(select.extra_tlvs);
  if (!r) return r;
  auto x = w->WriteVarint(1, select.session_id);
  if (!x) return x;
  x = w->WriteVarint(2, select.path_id);
  if (!x) return x;
  x = w->WriteVarint(3, static_cast<std::uint8_t>(select.mode));
  if (!x) return x;
  x = w->WriteVarint(4, static_cast<std::uint8_t>(select.security));
  if (!x) return x;
  x = w->WriteVarint(7, static_cast<std::uint8_t>(select.transport));
  if (!x) return x;
  x = w->WriteVarint(8, select.local_candidate_id);
  if (!x) return x;
  x = w->WriteVarint(9, select.remote_candidate_id);
  if (!x) return x;
  x = w->WriteVarint(10, select.tie_breaker);
  if (!x) return x;
  x = WriteFlagsExtension(w, select.flags);
  if (!x) return x;
  const std::string tlv_blob = EncodeTlvBlob(select.extra_tlvs);
  x = w->WriteBytes(12, std::span<const std::uint8_t>(
                            reinterpret_cast<const std::uint8_t*>(tlv_blob.data()),
                            tlv_blob.size()));
  if (!x) return x;
  x = w->WriteVarint(13, select.version);
  return x;
}

Result<P2pSelect> ReadSelectMessage(std::span<const std::uint8_t> bytes, std::uint64_t session,
                                    bool critical) {
  ProtoReader reader(bytes);
  P2pSelect select;
  select.version = kUvnpVersion2;
  select.session_id = session;
  for (;;) {
    std::uint32_t field = 0;
    ProtoWireType type{};
    auto tag = reader.ReadTag(&field, &type);
    if (IsError(tag, UV_EOF)) break;
    if (!tag) return Error(tag.error());
    if (field == 12 && type == ProtoWireType::kLengthDelimited) {
      auto b = reader.ReadBytes();
      if (!b) return Error(b.error());
      auto d = DecodeTlvBlob(*b, &select.extra_tlvs);
      if (!d) return Error(d.error());
      continue;
    }
    if (type == ProtoWireType::kVarint) {
      auto v = reader.ReadVarint();
      if (!v) return Error(v.error());
      switch (field) {
        case 1:
          if (*v == 0) return Error(UV_EINVAL);
          if (select.session_id != 0 && select.session_id != *v) return Error(UV_EINVAL);
          select.session_id = *v;
          break;
        case 2:
          if (*v > 0xFFFFFFFFu) return Error(UV_EINVAL);
          select.path_id = static_cast<std::uint32_t>(*v);
          break;
        case 3: {
          if (*v > 4) return Error(UV_EINVAL);
          const auto raw = static_cast<std::uint8_t>(*v);
          if (raw < static_cast<std::uint8_t>(P2pDataMode::kNone) ||
              raw > static_cast<std::uint8_t>(P2pDataMode::kTcpDirect)) {
            return Error(UV_EINVAL);
          }
          select.mode = static_cast<P2pDataMode>(raw);
          break;
        }
        case 4:
          if (*v < 1 || *v > 4) return Error(UV_EINVAL);
          select.security = static_cast<P2pSecurityMode>(*v);
          break;
        case 7:
          if (*v < 1 || *v > 3) return Error(UV_EINVAL);
          select.transport = static_cast<P2pTransport>(*v);
          break;
        case 8:
          if (*v > 0xFFFFu) return Error(UV_EINVAL);
          select.local_candidate_id = static_cast<std::uint16_t>(*v);
          break;
        case 9:
          if (*v > 0xFFFFu) return Error(UV_EINVAL);
          select.remote_candidate_id = static_cast<std::uint16_t>(*v);
          break;
        case 10:
          if (*v > 0xFFu) return Error(UV_EINVAL);
          select.tie_breaker = static_cast<std::uint8_t>(*v);
          break;
        case 11:
          if (*v > kP2pMsgKnownFlags) return Error(UV_ENOTSUP);
          select.flags = static_cast<std::uint16_t>(*v);
          break;
        case 13:
          if (*v > 2 || *v == 0) return Error(UV_EINVAL);
          select.version = static_cast<std::uint8_t>(*v);
          break;
        default:
          if (critical) return Error(UV_ENOTSUP);
          break;
      }
    } else {
      if (critical) return Error(UV_ENOTSUP);
      auto skip = reader.SkipField(type);
      if (!skip) return Error(skip.error());
    }
  }
  if (select.session_id == 0) return Error(UV_EINVAL);
  return select;
}

Result<void> WriteCommitMessage(ProtoWriter* w, const P2pCommit& commit) {
  if (commit.session_id == 0) return Error(UV_EINVAL);
  auto r = ValidateTlvs(commit.extra_tlvs);
  if (!r) return r;
  auto x = w->WriteVarint(1, commit.session_id);
  if (!x) return x;
  x = w->WriteVarint(2, commit.path_id);
  if (!x) return x;
  x = w->WriteVarint(3, static_cast<std::uint8_t>(commit.mode));
  if (!x) return x;
  x = w->WriteVarint(4, 0);  // error field reserved by the frozen contract
  if (!x) return x;
  x = w->WriteVarint(6, static_cast<std::uint8_t>(commit.transport));
  if (!x) return x;
  x = w->WriteVarint(7, static_cast<std::uint8_t>(commit.security));
  if (!x) return x;
  x = w->WriteVarint(8, commit.conv);
  if (!x) return x;
  x = w->WriteVarint(9, commit.session_tag);
  if (!x) return x;
  x = WriteFlagsExtension(w, commit.flags);
  if (!x) return x;
  const std::string tlv_blob = EncodeTlvBlob(commit.extra_tlvs);
  x = w->WriteBytes(12, std::span<const std::uint8_t>(
                            reinterpret_cast<const std::uint8_t*>(tlv_blob.data()),
                            tlv_blob.size()));
  if (!x) return x;
  x = w->WriteVarint(13, commit.version);
  return x;
}

Result<P2pCommit> ReadCommitMessage(std::span<const std::uint8_t> bytes, std::uint64_t session,
                                    bool critical) {
  ProtoReader reader(bytes);
  P2pCommit commit;
  commit.version = kUvnpVersion2;
  commit.session_id = session;
  for (;;) {
    std::uint32_t field = 0;
    ProtoWireType type{};
    auto tag = reader.ReadTag(&field, &type);
    if (IsError(tag, UV_EOF)) break;
    if (!tag) return Error(tag.error());
    if (field == 12 && type == ProtoWireType::kLengthDelimited) {
      auto b = reader.ReadBytes();
      if (!b) return Error(b.error());
      auto d = DecodeTlvBlob(*b, &commit.extra_tlvs);
      if (!d) return Error(d.error());
      continue;
    }
    if (type == ProtoWireType::kVarint) {
      auto v = reader.ReadVarint();
      if (!v) return Error(v.error());
      switch (field) {
        case 1:
          if (*v == 0) return Error(UV_EINVAL);
          if (commit.session_id != 0 && commit.session_id != *v) return Error(UV_EINVAL);
          commit.session_id = *v;
          break;
        case 2:
          if (*v > 0xFFFFFFFFu) return Error(UV_EINVAL);
          commit.path_id = static_cast<std::uint32_t>(*v);
          break;
        case 3: {
          if (*v > 4) return Error(UV_EINVAL);
          commit.mode = static_cast<P2pDataMode>(static_cast<std::uint8_t>(*v));
          break;
        }
        case 4:
          if ((*v != 0) && critical) return Error(UV_ENOTSUP);
          break;
        case 6:
          if (*v < 1 || *v > 3) return Error(UV_EINVAL);
          commit.transport = static_cast<P2pTransport>(*v);
          break;
        case 7:
          if (*v < 1 || *v > 4) return Error(UV_EINVAL);
          commit.security = static_cast<P2pSecurityMode>(*v);
          break;
        case 8:
          commit.conv = *v;
          break;
        case 9:
          if (*v > 0xFFFFFFFFu) return Error(UV_EINVAL);
          commit.session_tag = static_cast<std::uint32_t>(*v);
          break;
        case 11:
          if (*v > kP2pMsgKnownFlags) return Error(UV_ENOTSUP);
          commit.flags = static_cast<std::uint16_t>(*v);
          break;
        case 13:
          if (*v > 2 || *v == 0) return Error(UV_EINVAL);
          commit.version = static_cast<std::uint8_t>(*v);
          break;
        default:
          if (critical) return Error(UV_ENOTSUP);
          break;
      }
    } else {
      if (critical) return Error(UV_ENOTSUP);
      auto skip = reader.SkipField(type);
      if (!skip) return Error(skip.error());
    }
  }
  if (commit.session_id == 0) return Error(UV_EINVAL);
  return commit;
}

Result<void> WriteAbortMessage(ProtoWriter* w, const P2pAbort& abort) {
  if (abort.session_id == 0 || abort.reason.size() > 2048) return Error(UV_EINVAL);
  auto r = ValidateTlvs(abort.extra_tlvs);
  if (!r) return r;
  auto x = w->WriteVarint(1, abort.session_id);
  if (!x) return x;
  x = w->WriteVarint(2, static_cast<std::uint64_t>(static_cast<std::uint32_t>(abort.error_code)));
  if (!x) return x;
  x = w->WriteString(3, abort.reason);
  if (!x) return x;
  x = WriteFlagsExtension(w, abort.flags);
  if (!x) return x;
  const std::string tlv_blob = EncodeTlvBlob(abort.extra_tlvs);
  x = w->WriteBytes(12, std::span<const std::uint8_t>(
                            reinterpret_cast<const std::uint8_t*>(tlv_blob.data()),
                            tlv_blob.size()));
  if (!x) return x;
  x = w->WriteVarint(13, abort.version);
  return x;
}

Result<P2pAbort> ReadAbortMessage(std::span<const std::uint8_t> bytes, std::uint64_t session,
                                  bool critical) {
  ProtoReader reader(bytes);
  P2pAbort abort;
  abort.version = kUvnpVersion2;
  abort.session_id = session;
  for (;;) {
    std::uint32_t field = 0;
    ProtoWireType type{};
    auto tag = reader.ReadTag(&field, &type);
    if (IsError(tag, UV_EOF)) break;
    if (!tag) return Error(tag.error());
    if (field == 3 && type == ProtoWireType::kLengthDelimited) {
      auto b = reader.ReadBytes();
      if (!b) return Error(b.error());
      if (b->size() > 2048) return Error(UV_E2BIG);
      abort.reason.assign(reinterpret_cast<const char*>(b->data()), b->size());
      continue;
    }
    if (field == 12 && type == ProtoWireType::kLengthDelimited) {
      auto b = reader.ReadBytes();
      if (!b) return Error(b.error());
      auto d = DecodeTlvBlob(*b, &abort.extra_tlvs);
      if (!d) return Error(d.error());
      continue;
    }
    if (type == ProtoWireType::kVarint) {
      auto v = reader.ReadVarint();
      if (!v) return Error(v.error());
      switch (field) {
        case 1:
          if (*v == 0) return Error(UV_EINVAL);
          if (abort.session_id != 0 && abort.session_id != *v) return Error(UV_EINVAL);
          abort.session_id = *v;
          break;
        case 2:
          abort.error_code = static_cast<std::int32_t>(static_cast<std::uint32_t>(*v));
          break;
        case 11:
          if (*v > kP2pMsgKnownFlags) return Error(UV_ENOTSUP);
          abort.flags = static_cast<std::uint16_t>(*v);
          break;
        case 13:
          if (*v > 2 || *v == 0) return Error(UV_EINVAL);
          abort.version = static_cast<std::uint8_t>(*v);
          break;
        default:
          if (critical) return Error(UV_ENOTSUP);
          break;
      }
    } else {
      if (critical) return Error(UV_ENOTSUP);
      auto skip = reader.SkipField(type);
      if (!skip) return Error(skip.error());
    }
  }
  if (abort.session_id == 0) return Error(UV_EINVAL);
  return abort;
}

}  // namespace

ProtoWriter::ProtoWriter(std::size_t max_bytes) : max_bytes_(max_bytes) {}

Result<void> ProtoWriter::WriteTag(std::uint32_t field, ProtoWireType type) {
  if (field == 0 || field > 0x1FFFFFFFu) return Error(UV_EINVAL);
  const std::uint64_t tag = (static_cast<std::uint64_t>(field) << 3) |
                            static_cast<std::uint8_t>(type);
  std::uint8_t buf[10];
  std::size_t n = 0;
  std::uint64_t v = tag;
  do {
    buf[n] = static_cast<std::uint8_t>(v & 0x7F);
    v >>= 7;
    if (v != 0) buf[n] |= 0x80;
    ++n;
  } while (v != 0);
  if (out_.size() + n > max_bytes_) return Error(UV_E2BIG);
  out_.append(reinterpret_cast<const char*>(buf), n);
  return Result<void>{};
}

Result<void> ProtoWriter::WriteVarint(std::uint32_t field, std::uint64_t value) {
  auto r = WriteTag(field, ProtoWireType::kVarint);
  if (!r) return r;
  std::uint8_t buf[10];
  std::size_t n = 0;
  std::uint64_t v = value;
  do {
    buf[n] = static_cast<std::uint8_t>(v & 0x7F);
    v >>= 7;
    if (v != 0) buf[n] |= 0x80;
    ++n;
  } while (v != 0);
  if (out_.size() + n > max_bytes_) return Error(UV_E2BIG);
  out_.append(reinterpret_cast<const char*>(buf), n);
  return Result<void>{};
}

Result<void> ProtoWriter::WriteFixed32(std::uint32_t field, std::uint32_t value) {
  auto r = WriteTag(field, ProtoWireType::kFixed32);
  if (!r) return r;
  if (out_.size() + 4 > max_bytes_) return Error(UV_E2BIG);
  AppendU32(&out_, value);
  return Result<void>{};
}

Result<void> ProtoWriter::WriteFixed64(std::uint32_t field, std::uint64_t value) {
  auto r = WriteTag(field, ProtoWireType::kFixed64);
  if (!r) return r;
  if (out_.size() + 8 > max_bytes_) return Error(UV_E2BIG);
  AppendU64(&out_, value);
  return Result<void>{};
}

Result<void> ProtoWriter::WriteBytes(std::uint32_t field,
                                     std::span<const std::uint8_t> value) {
  if (value.size() > kUvnpMaxPayloadField) return Error(UV_E2BIG);
  auto r = WriteTag(field, ProtoWireType::kLengthDelimited);
  if (!r) return r;
  std::uint8_t len_buf[10];
  std::size_t n = 0;
  std::uint64_t v = value.size();
  do {
    len_buf[n] = static_cast<std::uint8_t>(v & 0x7F);
    v >>= 7;
    if (v != 0) len_buf[n] |= 0x80;
    ++n;
  } while (v != 0);
  if (out_.size() + n + value.size() > max_bytes_) return Error(UV_E2BIG);
  out_.append(reinterpret_cast<const char*>(len_buf), n);
  out_.append(reinterpret_cast<const char*>(value.data()), value.size());
  return Result<void>{};
}

Result<void> ProtoWriter::WriteString(std::uint32_t field, std::string_view value) {
  return WriteBytes(field, std::span<const std::uint8_t>(
                               reinterpret_cast<const std::uint8_t*>(value.data()),
                               value.size()));
}

Result<void> ProtoReader::ReadTag(std::uint32_t* field, ProtoWireType* type) {
  if (pos_ >= bytes_.size()) return Error(UV_EOF);
  auto v = ReadVarint();
  if (!v) return Error(v.error());
  if (*v > 0xFFFFFFFFu) return Error(UV_EINVAL);
  const std::uint32_t tag = static_cast<std::uint32_t>(*v);
  const std::uint32_t number = tag >> 3;
  if (number == 0 || number > 0x1FFFFFFFu) return Error(UV_EINVAL);
  const std::uint8_t raw = static_cast<std::uint8_t>(tag & 0x7);
  switch (raw) {
    case 0:
      *type = ProtoWireType::kVarint;
      break;
    case 1:
      *type = ProtoWireType::kFixed64;
      break;
    case 2:
      *type = ProtoWireType::kLengthDelimited;
      break;
    case 5:
      *type = ProtoWireType::kFixed32;
      break;
    default:
      return Error(UV_ENOTSUP);  // groups are not part of the supported subset
  }
  *field = number;
  return Result<void>{};
}

Result<std::uint64_t> ProtoReader::ReadVarint() {
  std::uint64_t value = 0;
  for (std::size_t i = 0; i < 10; ++i) {
    if (pos_ >= bytes_.size()) return Error(UV_EINVAL);
    const std::uint8_t byte = bytes_[pos_++];
    if (i == 9 && (byte & 0xFEu) != 0) return Error(UV_EINVAL);
    value |= static_cast<std::uint64_t>(byte & 0x7Fu) << (7 * i);
    if ((byte & 0x80u) == 0) return value;
  }
  return Error(UV_EINVAL);
}

Result<std::uint32_t> ProtoReader::ReadFixed32() {
  if (remaining() < 4) return Error(UV_EINVAL);
  const std::uint32_t v = ReadU32(bytes_, pos_);
  pos_ += 4;
  return v;
}

Result<std::uint64_t> ProtoReader::ReadFixed64() {
  if (remaining() < 8) return Error(UV_EINVAL);
  const std::uint64_t v = ReadU64(bytes_, pos_);
  pos_ += 8;
  return v;
}

Result<std::span<const std::uint8_t>> ProtoReader::ReadBytes() {
  auto len = ReadVarint();
  if (!len) return Error(len.error());
  if (*len > kUvnpMaxPayloadField) return Error(UV_E2BIG);
  if (*len > remaining()) return Error(UV_EINVAL);
  auto out = bytes_.subspan(pos_, static_cast<std::size_t>(*len));
  pos_ += static_cast<std::size_t>(*len);
  return out;
}

Result<void> ProtoReader::SkipField(ProtoWireType type) {
  switch (type) {
    case ProtoWireType::kVarint: {
      auto v = ReadVarint();
      return v ? Result<void>{} : Result<void>(Error(v.error()));
    }
    case ProtoWireType::kFixed64: {
      auto v = ReadFixed64();
      return v ? Result<void>{} : Result<void>(Error(v.error()));
    }
    case ProtoWireType::kLengthDelimited: {
      auto v = ReadBytes();
      return v ? Result<void>{} : Result<void>(Error(v.error()));
    }
    case ProtoWireType::kFixed32: {
      auto v = ReadFixed32();
      return v ? Result<void>{} : Result<void>(Error(v.error()));
    }
  }
  return Error(UV_ENOTSUP);
}

Result<std::string> EncodeUvnpNegotiationPacket(const P2pNegotiationMessage& message,
                                                std::uint16_t flags) {
  if ((flags & static_cast<std::uint16_t>(~kUvnpFlagKnownMask)) != 0) {
    return Error(UV_ENOTSUP);
  }
  std::uint64_t session_id = 0;
  ProtoWriter body(kUvnpMaxNegotiateBytes - kUvnpHeaderBytes);
  Result<void> wrote;
  std::visit(
      [&](const auto& value) {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, P2pOffer>) {
          session_id = value.session_id;
          wrote = WriteOfferMessage(&body, value, false);
        } else if constexpr (std::is_same_v<T, P2pAnswer>) {
          session_id = value.session_id;
          wrote = WriteAnswerMessage(&body, value);
        } else if constexpr (std::is_same_v<T, P2pCandidateSignal>) {
          session_id = value.session_id;
          wrote = WriteCandidateSignalMessage(&body, value);
        } else if constexpr (std::is_same_v<T, P2pSelect>) {
          session_id = value.session_id;
          wrote = WriteSelectMessage(&body, value);
        } else if constexpr (std::is_same_v<T, P2pCommit>) {
          session_id = value.session_id;
          wrote = WriteCommitMessage(&body, value);
        } else {
          session_id = value.session_id;
          wrote = WriteAbortMessage(&body, value);
        }
      },
      message);
  if (!wrote) return Error(wrote.error());
  if (session_id == 0) return Error(UV_EINVAL);
  // Validate message version/flags before wrapping.
  const std::uint8_t version = std::visit(
      [](const auto& value) { return static_cast<std::uint8_t>(value.version); }, message);
  if (version != 1 && version != 2) return Error(UV_EINVAL);
  std::uint16_t msg_flags = std::visit(
      [](const auto& value) { return value.flags; }, message);
  if ((msg_flags & static_cast<std::uint16_t>(~kP2pMsgKnownFlags)) != 0) {
    return Error(UV_ENOTSUP);
  }

  // Wrap as NegotiateEnvelope oneof: field 1=Offer, 2=Answer, 3=Candidate,
  // 4=Select, 5=Commit, 6=Abort.  The body writer already wrote the inner bytes
  // directly, so re-wrap by building the envelope with a length-delimited tag.
  std::string inner = body.TakeBytes();
  ProtoWriter envelope(kUvnpMaxNegotiateBytes - kUvnpHeaderBytes);
  std::uint32_t envelope_field = 0;
  std::visit(
      [&](const auto& value) {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, P2pOffer>) envelope_field = 1;
        else if constexpr (std::is_same_v<T, P2pAnswer>) envelope_field = 2;
        else if constexpr (std::is_same_v<T, P2pCandidateSignal>) envelope_field = 3;
        else if constexpr (std::is_same_v<T, P2pSelect>) envelope_field = 4;
        else if constexpr (std::is_same_v<T, P2pCommit>) envelope_field = 5;
        else envelope_field = 6;
      },
      message);
  auto w = envelope.WriteBytes(envelope_field,
                               std::span<const std::uint8_t>(
                                   reinterpret_cast<const std::uint8_t*>(inner.data()),
                                   inner.size()));
  if (!w) return Error(w.error());
  const std::string wrapped = envelope.TakeBytes();
  return EncodeUvnpPacket(
      UvnpMsgType::kP2pNegotiate, session_id,
      static_cast<std::uint16_t>(flags | kUvnpFlagProtobuf),
      std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(wrapped.data()),
                                   wrapped.size()));
}

Result<P2pMessageType> PeekUvnpNegotiationType(std::span<const std::uint8_t> packet) {
  auto hdr = ParseUvnpHeader(packet);
  if (!hdr) return Error(hdr.error());
  if (hdr->version == kUvnpVersionLegacy) {
    return PeekP2pMessageType(packet);
  }
  if (hdr->type != static_cast<std::uint8_t>(UvnpMsgType::kP2pNegotiate) ||
      (hdr->flags & kUvnpFlagProtobuf) == 0) {
    return Error(UV_ENOTSUP);
  }
  ProtoReader reader(packet.subspan(kUvnpHeaderBytes));
  std::uint32_t field = 0;
  ProtoWireType type{};
  auto tag = reader.ReadTag(&field, &type);
  if (!tag) return Error(IsError(tag, UV_EOF) ? UV_EINVAL : tag.error());
  if (type != ProtoWireType::kLengthDelimited || field < 1 || field > 6) {
    return Error(UV_ENOTSUP);
  }
  return static_cast<P2pMessageType>(field);
}

Result<P2pNegotiationMessage> DecodeUvnpNegotiationPacket(
    std::span<const std::uint8_t> packet) {
  auto hdr = ParseUvnpHeader(packet);
  if (!hdr) return Error(hdr.error());
  if (hdr->version == kUvnpVersionLegacy) {
    return DecodeP2pMessage(packet);
  }
  if (hdr->type != static_cast<std::uint8_t>(UvnpMsgType::kP2pNegotiate)) {
    return Error(UV_EINVAL);
  }
  if ((hdr->flags & kUvnpFlagProtobuf) == 0) return Error(UV_ENOTSUP);
  if (packet.size() > kUvnpMaxNegotiateBytes) return Error(UV_E2BIG);
  const bool critical = (hdr->flags & kUvnpFlagCritical) != 0;
  ProtoReader envelope(packet.subspan(kUvnpHeaderBytes));
  std::uint32_t selected_field = 0;
  std::span<const std::uint8_t> payload;
  for (;;) {
    std::uint32_t field = 0;
    ProtoWireType type{};
    auto tag = envelope.ReadTag(&field, &type);
    if (IsError(tag, UV_EOF)) break;
    if (!tag) return Error(tag.error());
    if (field >= 1 && field <= 6) {
      if (selected_field != 0) return Error(UV_EINVAL);
      if (type != ProtoWireType::kLengthDelimited) return Error(UV_EINVAL);
      auto b = envelope.ReadBytes();
      if (!b) return Error(b.error());
      selected_field = field;
      payload = *b;
    } else {
      if (critical) return Error(UV_ENOTSUP);
      auto skip = envelope.SkipField(type);
      if (!skip) return Error(skip.error());
    }
  }
  if (selected_field == 0) return Error(UV_EINVAL);
  switch (static_cast<P2pMessageType>(selected_field)) {
    case P2pMessageType::kOffer: {
      auto v = ReadOfferMessage(payload, hdr->session_id, critical);
      if (!v) return Error(v.error());
      return P2pNegotiationMessage{std::move(*v)};
    }
    case P2pMessageType::kAnswer: {
      auto v = ReadAnswerMessage(payload, hdr->session_id, critical);
      if (!v) return Error(v.error());
      return P2pNegotiationMessage{std::move(*v)};
    }
    case P2pMessageType::kCandidate: {
      auto v = ReadCandidateSignalMessage(payload, hdr->session_id, critical);
      if (!v) return Error(v.error());
      return P2pNegotiationMessage{std::move(*v)};
    }
    case P2pMessageType::kSelect: {
      auto v = ReadSelectMessage(payload, hdr->session_id, critical);
      if (!v) return Error(v.error());
      return P2pNegotiationMessage{std::move(*v)};
    }
    case P2pMessageType::kCommit: {
      auto v = ReadCommitMessage(payload, hdr->session_id, critical);
      if (!v) return Error(v.error());
      return P2pNegotiationMessage{std::move(*v)};
    }
    case P2pMessageType::kAbort: {
      auto v = ReadAbortMessage(payload, hdr->session_id, critical);
      if (!v) return Error(v.error());
      return P2pNegotiationMessage{std::move(*v)};
    }
  }
  return Error(UV_ENOTSUP);
}

#endif  // UVPP_HAS_P2P_PROTOBUF_WIRE

#endif  // UVPP_HAS_P2P_NEGOTIATION

}  // namespace uvpp