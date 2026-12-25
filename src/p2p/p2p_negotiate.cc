// uvpp - UVNP message layer, capability intersection and deterministic selection.
//
// SPDX-License-Identifier: MIT

#include <uvpp/p2p/p2p_negotiate.h>

#include <uvpp/core/clock.h>
#include <uvpp/core/error.h>

#include <uv.h>

#include <algorithm>
#include <cstring>
#include <limits>
#include <tuple>
#include <utility>

namespace uvpp {
namespace {

constexpr std::uint8_t kMagic[4] = {'U', 'V', 'N', 'P'};
constexpr std::size_t kEnvelopeHeader = 20;  // magic4+ver1+type1+flags2+session8+len4
constexpr std::size_t kStringLimit = 2048;
constexpr std::size_t kKeyShareLimit = 256;
constexpr std::size_t kPeerIdLimit = 256;

void AppendU8(std::string* out, std::uint8_t v) { out->push_back(static_cast<char>(v)); }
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
void AppendString(std::string* out, std::string_view s) {
  AppendU16(out, static_cast<std::uint16_t>(s.size()));
  out->append(s.data(), s.size());
}

class Reader {
 public:
  explicit Reader(std::span<const std::uint8_t> bytes) : bytes_(bytes) {}

  bool U8(std::uint8_t* out) {
    if (offset_ + 1 > bytes_.size()) return false;
    *out = bytes_[offset_++];
    return true;
  }
  bool U16(std::uint16_t* out) {
    if (offset_ + 2 > bytes_.size()) return false;
    *out = static_cast<std::uint16_t>(bytes_[offset_]) |
           static_cast<std::uint16_t>(bytes_[offset_ + 1] << 8);
    offset_ += 2;
    return true;
  }
  bool U32(std::uint32_t* out) {
    if (offset_ + 4 > bytes_.size()) return false;
    std::uint32_t v = 0;
    for (int i = 0; i < 4; ++i) v |= static_cast<std::uint32_t>(bytes_[offset_ + i]) << (8 * i);
    *out = v;
    offset_ += 4;
    return true;
  }
  bool U64(std::uint64_t* out) {
    if (offset_ + 8 > bytes_.size()) return false;
    std::uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v |= static_cast<std::uint64_t>(bytes_[offset_ + i]) << (8 * i);
    *out = v;
    offset_ += 8;
    return true;
  }
  bool I32(std::int32_t* out) {
    std::uint32_t raw = 0;
    if (!U32(&raw)) return false;
    std::memcpy(out, &raw, sizeof(raw));
    return true;
  }
  bool Bytes(std::size_t n, std::span<const std::uint8_t>* out) {
    if (offset_ + n > bytes_.size()) return false;
    *out = bytes_.subspan(offset_, n);
    offset_ += n;
    return true;
  }
  bool String(std::size_t limit, std::string* out) {
    std::uint16_t n = 0;
    if (!U16(&n) || n > limit) return false;
    std::span<const std::uint8_t> raw;
    if (!Bytes(n, &raw)) return false;
    out->assign(reinterpret_cast<const char*>(raw.data()), raw.size());
    return true;
  }
  std::size_t remaining() const noexcept { return bytes_.size() - offset_; }

 private:
  std::span<const std::uint8_t> bytes_;
  std::size_t offset_ = 0;
};

bool ValidTransport(std::uint8_t v) noexcept {
  return v >= static_cast<std::uint8_t>(P2pTransport::kKcp) &&
         v <= static_cast<std::uint8_t>(P2pTransport::kTcp);
}
bool ValidSecurity(std::uint8_t v) noexcept {
  return v >= static_cast<std::uint8_t>(P2pSecurityMode::kAead) &&
         v <= static_cast<std::uint8_t>(P2pSecurityMode::kPlain);
}
bool ValidDataMode(std::uint8_t v) noexcept {
  return v >= static_cast<std::uint8_t>(P2pDataMode::kQuicCipher) &&
         v <= static_cast<std::uint8_t>(P2pDataMode::kTcpDirect);
}
bool ValidReachability(std::uint8_t v) noexcept {
  return v >= static_cast<std::uint8_t>(P2pReachability::kHost) &&
         v <= static_cast<std::uint8_t>(P2pReachability::kRelay);
}

Result<void> ValidateEnvelopeFields(std::uint8_t version, std::uint16_t flags) {
  if (version != kP2pNegotiationVersion) return Error(UV_ENOTSUP);
  if ((flags & static_cast<std::uint16_t>(~kP2pMsgKnownFlags)) != 0) return Error(UV_ENOTSUP);
  return Result<void>{};
}

Result<void> ValidateTlvs(const std::vector<P2pTlv>& tlvs) {
  if (tlvs.size() > kP2pMaxExtraTlvs) return Error(UV_E2BIG);
  for (const auto& tlv : tlvs) {
    if (tlv.value.size() > kP2pMaxTlvValue) return Error(UV_E2BIG);
  }
  return Result<void>{};
}

void EncodeTlvs(std::string* out, const std::vector<P2pTlv>& tlvs) {
  std::vector<P2pTlv> sorted = tlvs;
  std::sort(sorted.begin(), sorted.end(), [](const P2pTlv& a, const P2pTlv& b) {
    return std::tie(a.id, a.flags, a.value) < std::tie(b.id, b.flags, b.value);
  });
  AppendU16(out, static_cast<std::uint16_t>(sorted.size()));
  for (const auto& tlv : sorted) {
    AppendU16(out, tlv.id);
    AppendU16(out, tlv.flags);
    AppendU16(out, static_cast<std::uint16_t>(tlv.value.size()));
    out->append(tlv.value);
  }
}

Result<void> DecodeTlvs(Reader* reader, std::vector<P2pTlv>* out) {
  std::uint16_t count = 0;
  if (!reader->U16(&count)) return Error(UV_EINVAL);
  if (count > kP2pMaxExtraTlvs) return Error(UV_E2BIG);
  out->clear();
  out->reserve(count);
  for (std::uint16_t i = 0; i < count; ++i) {
    P2pTlv tlv;
    std::uint16_t size = 0;
    if (!reader->U16(&tlv.id) || !reader->U16(&tlv.flags) || !reader->U16(&size)) {
      return Error(UV_EINVAL);
    }
    if (size > kP2pMaxTlvValue) return Error(UV_E2BIG);
    std::span<const std::uint8_t> raw;
    if (!reader->Bytes(size, &raw)) return Error(UV_EINVAL);
    tlv.value.assign(reinterpret_cast<const char*>(raw.data()), raw.size());
    // Critical unknown TLV: the receiver must not silently ignore it.
    if ((tlv.flags & kP2pTlvFlagCritical) != 0) return Error(UV_ENOTSUP);
    out->push_back(std::move(tlv));
  }
  if (reader->remaining() != 0) return Error(UV_EINVAL);
  return Result<void>{};
}

Result<void> AppendCandidate(std::string* out, const P2pCandidate& candidate) {
  if (candidate.id == 0) return Error(UV_EINVAL);
  if (!candidate.endpoint.valid()) return Error(UV_EINVAL);
  if ((candidate.transport_mask & ~static_cast<std::uint8_t>(
           P2pTransportBit(P2pTransport::kKcp) | P2pTransportBit(P2pTransport::kQuic) |
           P2pTransportBit(P2pTransport::kTcp))) != 0) {
    return Error(UV_EINVAL);
  }
  if (candidate.transport_mask == 0) return Error(UV_EINVAL);
  if (!ValidReachability(static_cast<std::uint8_t>(candidate.reachability))) return Error(UV_EINVAL);

  AppendU16(out, candidate.id);
  const Endpoint& ep = candidate.endpoint;
  const int family = ep.family();
  AppendU8(out, static_cast<std::uint8_t>(family == AF_INET ? 4 : 6));
  AppendU16(out, static_cast<std::uint16_t>(ep.port()));
  const sockaddr* raw = ep.raw();
  if (family == AF_INET) {
    const auto* sin = reinterpret_cast<const sockaddr_in*>(raw);
    const auto* p = reinterpret_cast<const std::uint8_t*>(&sin->sin_addr);
    out->append(reinterpret_cast<const char*>(p), 4);
  } else if (family == AF_INET6) {
    const auto* sin6 = reinterpret_cast<const sockaddr_in6*>(raw);
    const auto* p = reinterpret_cast<const std::uint8_t*>(&sin6->sin6_addr);
    out->append(reinterpret_cast<const char*>(p), 16);
  } else {
    return Error(UV_EINVAL);
  }
  AppendU8(out, candidate.transport_mask);
  AppendU8(out, static_cast<std::uint8_t>(candidate.reachability));
  AppendU8(out, candidate.direct_public ? 1 : 0);
  AppendU32(out, candidate.priority);
  AppendU16(out, candidate.latency_ms);
  AppendU16(out, candidate.loss_permille);
  AppendU16(out, candidate.relay_cost);
  return Result<void>{};
}

Result<P2pCandidate> DecodeCandidate(Reader* reader) {
  P2pCandidate candidate;
  std::uint8_t family = 0;
  std::uint16_t port = 0;
  if (!reader->U16(&candidate.id) || !reader->U8(&family) || !reader->U16(&port)) {
    return Error(UV_EINVAL);
  }
  if (candidate.id == 0) return Error(UV_EINVAL);
  std::span<const std::uint8_t> addr;
  const std::size_t addr_len = family == 4 ? 4 : (family == 6 ? 16 : 0);
  if (addr_len == 0 || !reader->Bytes(addr_len, &addr)) return Error(UV_EINVAL);
  char text[64] = {};
  if (family == 4) {
    sockaddr_in sin{};
    sin.sin_family = AF_INET;
    sin.sin_port = htons(port);
    std::memcpy(&sin.sin_addr, addr.data(), 4);
    if (uv_ip4_name(&sin, text, sizeof(text)) < 0) return Error(UV_EINVAL);
    if (Endpoint::ParseIpv4(text, port, &candidate.endpoint) != 0) return Error(UV_EINVAL);
  } else {
    sockaddr_in6 sin6{};
    sin6.sin6_family = AF_INET6;
    sin6.sin6_port = htons(port);
    std::memcpy(&sin6.sin6_addr, addr.data(), 16);
    if (uv_ip6_name(&sin6, text, sizeof(text)) < 0) return Error(UV_EINVAL);
    if (Endpoint::ParseIpv6(text, port, &candidate.endpoint) != 0) return Error(UV_EINVAL);
  }
  std::uint8_t reach = 0;
  std::uint8_t direct = 0;
  if (!reader->U8(&candidate.transport_mask) || !reader->U8(&reach) || !reader->U8(&direct) ||
      !reader->U32(&candidate.priority) || !reader->U16(&candidate.latency_ms) ||
      !reader->U16(&candidate.loss_permille) || !reader->U16(&candidate.relay_cost)) {
    return Error(UV_EINVAL);
  }
  if ((candidate.transport_mask & ~static_cast<std::uint8_t>(
           P2pTransportBit(P2pTransport::kKcp) | P2pTransportBit(P2pTransport::kQuic) |
           P2pTransportBit(P2pTransport::kTcp))) != 0 ||
      candidate.transport_mask == 0 || !ValidReachability(reach) || direct > 1) {
    return Error(UV_EINVAL);
  }
  candidate.reachability = static_cast<P2pReachability>(reach);
  candidate.direct_public = direct != 0;
  return candidate;
}

Result<void> AppendCapabilities(std::string* out, const P2pCapabilitySet& caps) {
  if (caps.size > kP2pMaxCapabilities) return Error(UV_E2BIG);
  std::array<P2pCapability, kP2pMaxCapabilities> sorted{};
  std::copy_n(caps.items.begin(), caps.size, sorted.begin());
  std::sort(sorted.begin(), sorted.begin() + static_cast<std::ptrdiff_t>(caps.size),
            [](const P2pCapability& a, const P2pCapability& b) {
              return std::tie(a.transport, a.security) < std::tie(b.transport, b.security);
            });
  AppendU8(out, static_cast<std::uint8_t>(caps.size));
  for (std::size_t i = 0; i < caps.size; ++i) {
    const auto& cap = sorted[i];
    if (!ValidTransport(static_cast<std::uint8_t>(cap.transport)) ||
        !ValidSecurity(static_cast<std::uint8_t>(cap.security))) {
      return Error(UV_EINVAL);
    }
    if (i > 0 && sorted[i - 1].transport == cap.transport &&
        sorted[i - 1].security == cap.security) {
      return Error(UV_EINVAL);
    }
    AppendU8(out, static_cast<std::uint8_t>(cap.transport));
    AppendU8(out, static_cast<std::uint8_t>(cap.security));
    std::uint8_t bits = 0;
    if (cap.supports_migration) bits |= 0x01;
    if (cap.supports_relay) bits |= 0x02;
    if (cap.supports_fec) bits |= 0x04;
    AppendU8(out, bits);
    AppendU8(out, cap.preference);
  }
  return Result<void>{};
}

Result<P2pCapabilitySet> DecodeCapabilities(Reader* reader) {
  P2pCapabilitySet caps;
  std::uint8_t count = 0;
  if (!reader->U8(&count)) return Error(UV_EINVAL);
  if (count > kP2pMaxCapabilities) return Error(UV_E2BIG);
  for (std::uint8_t i = 0; i < count; ++i) {
    std::uint8_t transport = 0, security = 0, bits = 0, preference = 0;
    if (!reader->U8(&transport) || !reader->U8(&security) || !reader->U8(&bits) ||
        !reader->U8(&preference)) {
      return Error(UV_EINVAL);
    }
    if (!ValidTransport(transport) || !ValidSecurity(security)) return Error(UV_ENOTSUP);
    if ((bits & ~0x07u) != 0) return Error(UV_ENOTSUP);
    P2pCapability cap;
    cap.transport = static_cast<P2pTransport>(transport);
    cap.security = static_cast<P2pSecurityMode>(security);
    cap.supports_migration = (bits & 0x01) != 0;
    cap.supports_relay = (bits & 0x02) != 0;
    cap.supports_fec = (bits & 0x04) != 0;
    cap.preference = preference;
    if (caps.Contains(cap.transport, cap.security)) return Error(UV_EINVAL);
    caps.items[caps.size++] = cap;
  }
  return caps;
}

Result<void> AppendCandidates(std::string* out, const std::vector<P2pCandidate>& candidates) {
  if (candidates.size() > kP2pMaxCandidates) return Error(UV_E2BIG);
  AppendU8(out, static_cast<std::uint8_t>(candidates.size()));
  for (const auto& candidate : candidates) {
    auto rc = AppendCandidate(out, candidate);
    if (!rc) return rc;
  }
  return Result<void>{};
}

Result<std::vector<P2pCandidate>> DecodeCandidates(Reader* reader) {
  std::uint8_t count = 0;
  if (!reader->U8(&count)) return Error(UV_EINVAL);
  if (count > kP2pMaxCandidates) return Error(UV_E2BIG);
  std::vector<P2pCandidate> candidates;
  candidates.reserve(count);
  for (std::uint8_t i = 0; i < count; ++i) {
    auto candidate = DecodeCandidate(reader);
    if (!candidate) return Error(candidate.error());
    candidates.push_back(std::move(*candidate));
  }
  return candidates;
}

Result<std::string> WrapEnvelope(P2pMessageType type, std::uint8_t version, std::uint16_t flags,
                                 std::uint64_t session_id, std::string body) {
  auto valid = ValidateEnvelopeFields(version, flags);
  if (!valid) return Error(valid.error());
  if (body.size() > kP2pMaxMessageBytes - kEnvelopeHeader) return Error(UV_E2BIG);
  std::string out;
  out.reserve(kEnvelopeHeader + body.size());
  out.append(reinterpret_cast<const char*>(kMagic), sizeof(kMagic));
  AppendU8(&out, version);
  AppendU8(&out, static_cast<std::uint8_t>(type));
  AppendU16(&out, flags);
  AppendU64(&out, session_id);
  AppendU32(&out, static_cast<std::uint32_t>(body.size()));
  out.append(body);
  return out;
}

struct Envelope {
  std::uint8_t version = 0;
  P2pMessageType type = P2pMessageType::kOffer;
  std::uint16_t flags = 0;
  std::uint64_t session_id = 0;
  std::span<const std::uint8_t> body;
};

Result<Envelope> ParseEnvelope(std::span<const std::uint8_t> bytes) {
  if (bytes.size() < kEnvelopeHeader) return Error(UV_EINVAL);
  if (std::memcmp(bytes.data(), kMagic, sizeof(kMagic)) != 0) return Error(UV_EINVAL);
  Envelope env;
  env.version = bytes[4];
  const std::uint8_t type = bytes[5];
  if (env.version != kP2pNegotiationVersion) return Error(UV_ENOTSUP);
  if (type < static_cast<std::uint8_t>(P2pMessageType::kOffer) ||
      type > static_cast<std::uint8_t>(P2pMessageType::kAbort)) {
    return Error(UV_ENOTSUP);
  }
  env.type = static_cast<P2pMessageType>(type);
  env.flags = static_cast<std::uint16_t>(bytes[6]) |
              static_cast<std::uint16_t>(bytes[7] << 8);
  if ((env.flags & static_cast<std::uint16_t>(~kP2pMsgKnownFlags)) != 0) {
    return Error(UV_ENOTSUP);
  }
  Reader header(bytes.subspan(8));
  std::uint32_t body_len_field = 0;
  if (!header.U64(&env.session_id) || !header.U32(&body_len_field)) return Error(UV_EINVAL);
  const std::size_t body_len = body_len_field;
  if (body_len != bytes.size() - kEnvelopeHeader) return Error(UV_EINVAL);
  env.body = bytes.subspan(kEnvelopeHeader, body_len);
  return env;
}

}  // namespace

P2pCapabilitySet MakeP2pCapabilities(std::initializer_list<P2pCapability> items) {
  P2pCapabilitySet set;
  for (const auto& item : items) {
    if (!set.Add(item)) break;
  }
  return set;
}

Result<void> P2pCapabilitySet::Add(const P2pCapability& capability) {
  if (!ValidTransport(static_cast<std::uint8_t>(capability.transport)) ||
      !ValidSecurity(static_cast<std::uint8_t>(capability.security))) {
    return Error(UV_EINVAL);
  }
  if (Contains(capability.transport, capability.security)) return Error(UV_EEXIST);
  if (size >= kP2pMaxCapabilities) return Error(UV_E2BIG);
  items[size++] = capability;
  return Result<void>{};
}

bool P2pCapabilitySet::Contains(P2pTransport transport, P2pSecurityMode security) const noexcept {
  return Find(transport, security) != nullptr;
}

const P2pCapability* P2pCapabilitySet::Find(P2pTransport transport,
                                             P2pSecurityMode security) const noexcept {
  for (std::size_t i = 0; i < size; ++i) {
    if (items[i].transport == transport && items[i].security == security) return &items[i];
  }
  return nullptr;
}

P2pLocalEnvironment DefaultP2pEnvironment() noexcept {
  P2pLocalEnvironment env;
#if defined(UVPP_HAS_P2P_QUIC) && UVPP_HAS_P2P_QUIC
  env.quic_available = true;
#endif
#if defined(UVPP_HAS_P2P_TCP) && UVPP_HAS_P2P_TCP
  env.tcp_tls_available = true;
#endif
#if defined(UVPP_HAS_KCP_FEC) && UVPP_HAS_KCP_FEC
  env.kcp_fec_available = true;
#endif
  return env;
}

std::uint8_t P2pSupportedDataModes(const P2pCapabilitySet& caps,
                                   const P2pLocalEnvironment& env) noexcept {
  std::uint8_t modes = 0;
  const bool has_quic_transport =
      caps.Contains(P2pTransport::kQuic, P2pSecurityMode::kTransportNative) ||
      caps.Contains(P2pTransport::kQuic, P2pSecurityMode::kAead);
  if (env.quic_available && has_quic_transport) modes |= kP2pModeBitQuicCipher;

  const P2pCapability* kcp = caps.Find(P2pTransport::kKcp, P2pSecurityMode::kAead);
  if (kcp != nullptr) {
    modes |= kP2pModeBitKcpCipher;
    if (env.kcp_fec_available && kcp->supports_fec) modes |= kP2pModeBitKcpCipherFec;
  }
  const bool has_tcp_transport =
      caps.Contains(P2pTransport::kTcp, P2pSecurityMode::kTransportNative) ||
      caps.Contains(P2pTransport::kTcp, P2pSecurityMode::kAead);
  if (env.tcp_tls_available && has_tcp_transport) modes |= kP2pModeBitTcpDirect;
  return modes;
}

std::uint8_t P2pIntersectDataModes(const P2pOffer& offer, const P2pAnswer& answer,
                                   const P2pLocalEnvironment& env) noexcept {
  if (offer.version != kP2pNegotiationVersion || answer.version != kP2pNegotiationVersion) return 0;
  if (offer.session_id == 0 || offer.session_id != answer.session_id) return 0;
  const std::uint8_t declared = offer.modes & answer.modes;
  if (declared == 0) return 0;

  std::uint8_t common = 0;
  const bool quic_native =
      offer.capabilities.Contains(P2pTransport::kQuic, P2pSecurityMode::kTransportNative) &&
      answer.capabilities.Contains(P2pTransport::kQuic, P2pSecurityMode::kTransportNative);
  const bool quic_aead =
      offer.capabilities.Contains(P2pTransport::kQuic, P2pSecurityMode::kAead) &&
      answer.capabilities.Contains(P2pTransport::kQuic, P2pSecurityMode::kAead);
  if (env.quic_available && (declared & kP2pModeBitQuicCipher) != 0 &&
      (quic_native || quic_aead)) {
    common |= kP2pModeBitQuicCipher;
  }

  const P2pCapability* okcp = offer.capabilities.Find(P2pTransport::kKcp, P2pSecurityMode::kAead);
  const P2pCapability* akcp = answer.capabilities.Find(P2pTransport::kKcp, P2pSecurityMode::kAead);
  if (okcp != nullptr && akcp != nullptr && (declared & kP2pModeBitKcpCipher) != 0) {
    common |= kP2pModeBitKcpCipher;
    if (env.kcp_fec_available && (declared & kP2pModeBitKcpCipherFec) != 0 &&
        okcp->supports_fec && akcp->supports_fec) {
      common |= kP2pModeBitKcpCipherFec;
    }
  }

  const bool tcp_native =
      offer.capabilities.Contains(P2pTransport::kTcp, P2pSecurityMode::kTransportNative) &&
      answer.capabilities.Contains(P2pTransport::kTcp, P2pSecurityMode::kTransportNative);
  const bool tcp_aead =
      offer.capabilities.Contains(P2pTransport::kTcp, P2pSecurityMode::kAead) &&
      answer.capabilities.Contains(P2pTransport::kTcp, P2pSecurityMode::kAead);
  if (env.tcp_tls_available && (declared & kP2pModeBitTcpDirect) != 0 &&
      (tcp_native || tcp_aead)) {
    common |= kP2pModeBitTcpDirect;
  }
  return common;
}

namespace {

bool HasEligibleTcpPair(const P2pOffer& offer, const P2pAnswer& answer) noexcept {
  const auto tcp_bit = P2pTransportBit(P2pTransport::kTcp);
  for (const auto& local : offer.candidates) {
    if (!local.direct_public || local.reachability != P2pReachability::kDirectPublic ||
        (local.transport_mask & tcp_bit) == 0) {
      continue;
    }
    for (const auto& remote : answer.candidates) {
      if (!remote.direct_public || remote.reachability != P2pReachability::kDirectPublic ||
          (remote.transport_mask & tcp_bit) == 0) {
        continue;
      }
      if (!answer.accepted_candidate_ids.empty() &&
          std::find(answer.accepted_candidate_ids.begin(), answer.accepted_candidate_ids.end(),
                    local.id) == answer.accepted_candidate_ids.end()) {
        continue;
      }
      return true;
    }
  }
  return false;
}

Result<void> ValidatePolicy(const P2pSelectionPolicy& policy) {
  if (policy.require_secure && policy.allow_plaintext) return Error(UV_EINVAL);
  return Result<void>{};
}

P2pSecurityMode PickSecurity(const P2pOffer& offer, const P2pAnswer& answer,
                             P2pTransport transport) noexcept {
  if ((transport == P2pTransport::kQuic || transport == P2pTransport::kTcp) &&
      offer.capabilities.Contains(transport, P2pSecurityMode::kTransportNative) &&
      answer.capabilities.Contains(transport, P2pSecurityMode::kTransportNative)) {
    return P2pSecurityMode::kTransportNative;
  }
  if (offer.capabilities.Contains(transport, P2pSecurityMode::kAead) &&
      answer.capabilities.Contains(transport, P2pSecurityMode::kAead)) {
    return P2pSecurityMode::kAead;
  }
  return P2pSecurityMode::kPlain;
}

bool ModeLegal(P2pDataMode mode, P2pTransport transport, P2pSecurityMode security) noexcept {
  switch (mode) {
    case P2pDataMode::kQuicCipher:
      return transport == P2pTransport::kQuic &&
             (security == P2pSecurityMode::kTransportNative || security == P2pSecurityMode::kAead);
    case P2pDataMode::kKcpCipher:
    case P2pDataMode::kKcpCipherFec:
      return transport == P2pTransport::kKcp && security == P2pSecurityMode::kAead;
    case P2pDataMode::kTcpDirect:
      return transport == P2pTransport::kTcp &&
             (security == P2pSecurityMode::kTransportNative || security == P2pSecurityMode::kAead);
    case P2pDataMode::kNone:
      return false;
  }
  return false;
}

}  // namespace

Result<P2pDataMode> ChooseP2pInitialMode(const P2pOffer& offer, const P2pAnswer& answer,
                                         const P2pSelectionPolicy& policy,
                                         const P2pLocalEnvironment& environment) {
  auto vp = ValidatePolicy(policy);
  if (!vp) return Error(vp.error());
  if (answer.error_code != 0) return Error(answer.error_code < 0 ? answer.error_code : UV_ECONNREFUSED);
  const std::uint8_t modes = P2pIntersectDataModes(offer, answer, environment);
  if (modes == 0) return Error(UV_ENOTSUP);

  if (policy.prefer_direct_public_tcp && (modes & kP2pModeBitTcpDirect) != 0 &&
      HasEligibleTcpPair(offer, answer)) {
    return P2pDataMode::kTcpDirect;
  }
  if (policy.initial_loss_percent >= 20.0 && (modes & kP2pModeBitKcpCipherFec) != 0) {
    return P2pDataMode::kKcpCipherFec;
  }
  if ((modes & kP2pModeBitQuicCipher) != 0) return P2pDataMode::kQuicCipher;
  if ((modes & kP2pModeBitKcpCipher) != 0) return P2pDataMode::kKcpCipher;
  if ((modes & kP2pModeBitKcpCipherFec) != 0) return P2pDataMode::kKcpCipherFec;
  return Error(UV_ENOTSUP);
}

namespace {

struct SelectedModeInfo {
  P2pDataMode mode = P2pDataMode::kNone;
  P2pTransport transport = P2pTransport::kKcp;
  P2pSecurityMode security = P2pSecurityMode::kAead;
};

SelectedModeInfo ModeInfo(const P2pOffer& offer, const P2pAnswer& answer, P2pDataMode mode) {
  P2pTransport transport = P2pTransport::kKcp;
  switch (mode) {
    case P2pDataMode::kQuicCipher:
      transport = P2pTransport::kQuic;
      break;
    case P2pDataMode::kKcpCipher:
    case P2pDataMode::kKcpCipherFec:
      transport = P2pTransport::kKcp;
      break;
    case P2pDataMode::kTcpDirect:
      transport = P2pTransport::kTcp;
      break;
    case P2pDataMode::kNone:
      break;
  }
  return SelectedModeInfo{mode, transport, PickSecurity(offer, answer, transport)};
}

const P2pCandidate* FindCandidate(const std::vector<P2pCandidate>& candidates, std::uint16_t id) {
  for (const auto& candidate : candidates) {
    if (candidate.id == id) return &candidate;
  }
  return nullptr;
}

}  // namespace

Result<P2pSelection> SelectP2pPath(const P2pOffer& offer, const P2pAnswer& answer,
                                   const P2pSelectionPolicy& policy,
                                   const P2pLocalEnvironment& environment) {
  auto mode = ChooseP2pInitialMode(offer, answer, policy, environment);
  if (!mode) return Error(mode.error());
  const std::uint8_t common_modes = P2pIntersectDataModes(offer, answer, environment);
  if ((common_modes & P2pDataModeBit(*mode)) == 0) return Error(UV_ENOTSUP);
  const SelectedModeInfo info = ModeInfo(offer, answer, *mode);
  if (!ModeLegal(info.mode, info.transport, info.security)) return Error(UV_ENOTSUP);

  const auto transport_bit = P2pTransportBit(info.transport);
  const P2pCapability* local_cap = offer.capabilities.Find(info.transport, info.security);
  const P2pCapability* remote_cap = answer.capabilities.Find(info.transport, info.security);
  if (local_cap == nullptr || remote_cap == nullptr) return Error(UV_ENOTSUP);

  const bool migration_bonus = local_cap->supports_migration && remote_cap->supports_migration;
  bool found = false;
  P2pSelection best;
  for (const auto& local : offer.candidates) {
    if ((local.transport_mask & transport_bit) == 0) continue;
    if (info.mode == P2pDataMode::kTcpDirect &&
        (!local.direct_public || local.reachability != P2pReachability::kDirectPublic)) {
      continue;
    }
    if (!answer.accepted_candidate_ids.empty() &&
        std::find(answer.accepted_candidate_ids.begin(), answer.accepted_candidate_ids.end(),
                  local.id) == answer.accepted_candidate_ids.end()) {
      continue;
    }
    for (const auto& remote : answer.candidates) {
      if ((remote.transport_mask & transport_bit) == 0) continue;
      if (info.mode == P2pDataMode::kTcpDirect &&
          (!remote.direct_public || remote.reachability != P2pReachability::kDirectPublic)) {
        continue;
      }
      const int latency = (static_cast<int>(local.latency_ms) + remote.latency_ms) / 2;
      const int loss = (static_cast<int>(local.loss_permille) + remote.loss_permille) / 2;
      const int latency_bucket = std::max(0, 10 - latency / 20);
      const int loss_bucket = std::max(0, 10 - loss / 100);
      const std::int64_t score =
          (migration_bonus ? policy.weights.migration_bonus : 0) +
          static_cast<std::int64_t>(local_cap->preference) * policy.weights.preference_local +
          static_cast<std::int64_t>(remote_cap->preference) * policy.weights.preference_remote +
          static_cast<std::int64_t>(latency_bucket) * policy.weights.latency_bucket +
          static_cast<std::int64_t>(loss_bucket) * policy.weights.loss_bucket -
          static_cast<std::int64_t>(local.relay_cost) - remote.relay_cost;
      P2pSelection candidate;
      candidate.mode = info.mode;
      candidate.transport = info.transport;
      candidate.security = info.security;
      candidate.local_candidate_id = local.id;
      candidate.remote_candidate_id = remote.id;
      candidate.path_id = (static_cast<std::uint32_t>(local.id) << 16) | remote.id;
      candidate.score = score;
      candidate.common_modes = common_modes;
      if (!found) {
        best = candidate;
        found = true;
        continue;
      }
      const bool prefer_higher_id = (offer.tie_breaker & 0x01u) != 0;
      const bool better =
          score > best.score ||
          (score == best.score &&
           ((prefer_higher_id && candidate.path_id > best.path_id) ||
            (!prefer_higher_id && candidate.path_id < best.path_id)));
      if (better) best = candidate;
    }
  }
  if (!found) return Error(UV_ENOTCONN);
  return best;
}

Result<void> ValidateP2pSelect(const P2pOffer& offer, const P2pAnswer& answer,
                               const P2pSelect& select, const P2pSelectionPolicy& policy,
                               const P2pLocalEnvironment& environment) {
  auto vp = ValidatePolicy(policy);
  if (!vp) return Error(vp.error());
  if (select.version != kP2pNegotiationVersion) return Error(UV_ENOTSUP);
  if (select.session_id == 0 || select.session_id != offer.session_id ||
      select.session_id != answer.session_id) {
    return Error(UV_EINVAL);
  }
  if (answer.error_code != 0) return Error(answer.error_code < 0 ? answer.error_code : UV_ECONNREFUSED);
  const std::uint8_t modes = P2pIntersectDataModes(offer, answer, environment);
  if (select.mode == P2pDataMode::kNone || (modes & P2pDataModeBit(select.mode)) == 0) {
    return Error(UV_ENOTSUP);
  }
  if (select.security == P2pSecurityMode::kPlainTag || select.security == P2pSecurityMode::kPlain) {
    return Error(UV_EACCES);
  }
  if (!ModeLegal(select.mode, select.transport, select.security)) return Error(UV_EINVAL);
  if (select.mode == P2pDataMode::kTcpDirect && !policy.prefer_direct_public_tcp) {
    return Error(UV_ENOTSUP);
  }
  if (!offer.capabilities.Contains(select.transport, select.security) ||
      !answer.capabilities.Contains(select.transport, select.security)) {
    return Error(UV_ENOTSUP);
  }
  const P2pCandidate* local = FindCandidate(offer.candidates, select.local_candidate_id);
  const P2pCandidate* remote = FindCandidate(answer.candidates, select.remote_candidate_id);
  if (local == nullptr || remote == nullptr) return Error(UV_EINVAL);
  const auto bit = P2pTransportBit(select.transport);
  if ((local->transport_mask & bit) == 0 || (remote->transport_mask & bit) == 0) {
    return Error(UV_ENOTSUP);
  }
  if (!answer.accepted_candidate_ids.empty() &&
      std::find(answer.accepted_candidate_ids.begin(), answer.accepted_candidate_ids.end(),
                local->id) == answer.accepted_candidate_ids.end()) {
    return Error(UV_EACCES);
  }
  if (select.mode == P2pDataMode::kTcpDirect &&
      (!local->direct_public || !remote->direct_public ||
       local->reachability != P2pReachability::kDirectPublic ||
       remote->reachability != P2pReachability::kDirectPublic)) {
    return Error(UV_ENOTSUP);
  }
  const std::uint32_t expected_path =
      (static_cast<std::uint32_t>(local->id) << 16) | remote->id;
  if (select.path_id != expected_path) return Error(UV_EINVAL);
  return Result<void>{};
}

Result<std::string> EncodeP2pOffer(const P2pOffer& offer) {
  auto vf = ValidateEnvelopeFields(offer.version, offer.flags);
  if (!vf) return Error(vf.error());
  if (offer.session_id == 0 || offer.local_peer_id.size() > kPeerIdLimit ||
      offer.signaling_ticket.size() > kStringLimit || offer.key_share.size() > kKeyShareLimit) {
    return Error(UV_EINVAL);
  }
  std::string body;
  AppendU64(&body, offer.nonce);
  AppendU64(&body, offer.expires_ms);
  AppendU32(&body, offer.preferred_order);
  AppendU8(&body, offer.tie_breaker);
  AppendU8(&body, offer.modes);
  AppendString(&body, offer.local_peer_id);
  AppendString(&body, offer.signaling_ticket);
  AppendString(&body, offer.key_share);
  auto caps = AppendCapabilities(&body, offer.capabilities);
  if (!caps) return Error(caps.error());
  auto candidates = AppendCandidates(&body, offer.candidates);
  if (!candidates) return Error(candidates.error());
  auto tlvs = ValidateTlvs(offer.extra_tlvs);
  if (!tlvs) return Error(tlvs.error());
  EncodeTlvs(&body, offer.extra_tlvs);
  return WrapEnvelope(P2pMessageType::kOffer, offer.version, offer.flags, offer.session_id,
                      std::move(body));
}

Result<P2pOffer> DecodeP2pOffer(std::span<const std::uint8_t> bytes) {
  auto env = ParseEnvelope(bytes);
  if (!env) return Error(env.error());
  if (env->type != P2pMessageType::kOffer) return Error(UV_EINVAL);
  Reader reader(env->body);
  P2pOffer offer;
  offer.version = env->version;
  offer.flags = env->flags;
  offer.session_id = env->session_id;
  if (!reader.U64(&offer.nonce) || !reader.U64(&offer.expires_ms) ||
      !reader.U32(&offer.preferred_order)) {
    return Error(UV_EINVAL);
  }
  if (!reader.U8(&offer.tie_breaker) || !reader.U8(&offer.modes)) return Error(UV_EINVAL);
  if (!reader.String(kPeerIdLimit, &offer.local_peer_id) ||
      !reader.String(kStringLimit, &offer.signaling_ticket) ||
      !reader.String(kKeyShareLimit, &offer.key_share)) {
    return Error(UV_EINVAL);
  }
  auto caps = DecodeCapabilities(&reader);
  if (!caps) return Error(caps.error());
  offer.capabilities = std::move(*caps);
  auto candidates = DecodeCandidates(&reader);
  if (!candidates) return Error(candidates.error());
  offer.candidates = std::move(*candidates);
  auto tlvs = DecodeTlvs(&reader, &offer.extra_tlvs);
  if (!tlvs) return Error(tlvs.error());
  if (offer.session_id == 0) return Error(UV_EINVAL);
  return offer;
}

Result<std::string> EncodeP2pAnswer(const P2pAnswer& answer) {
  auto vf = ValidateEnvelopeFields(answer.version, answer.flags);
  if (!vf) return Error(vf.error());
  if (answer.session_id == 0 || answer.local_peer_id.size() > kPeerIdLimit ||
      answer.key_share.size() > kKeyShareLimit ||
      answer.accepted_candidate_ids.size() > kP2pMaxCandidates) {
    return Error(UV_EINVAL);
  }
  std::string body;
  AppendU64(&body, answer.nonce);
  AppendU8(&body, answer.modes);
  AppendString(&body, answer.local_peer_id);
  AppendString(&body, answer.key_share);
  auto caps = AppendCapabilities(&body, answer.capabilities);
  if (!caps) return Error(caps.error());
  auto candidates = AppendCandidates(&body, answer.candidates);
  if (!candidates) return Error(candidates.error());
  AppendU8(&body, static_cast<std::uint8_t>(answer.accepted_candidate_ids.size()));
  for (auto id : answer.accepted_candidate_ids) AppendU16(&body, id);
  AppendU32(&body, static_cast<std::uint32_t>(answer.error_code));
  auto tlvs = ValidateTlvs(answer.extra_tlvs);
  if (!tlvs) return Error(tlvs.error());
  EncodeTlvs(&body, answer.extra_tlvs);
  return WrapEnvelope(P2pMessageType::kAnswer, answer.version, answer.flags, answer.session_id,
                      std::move(body));
}

Result<P2pAnswer> DecodeP2pAnswer(std::span<const std::uint8_t> bytes) {
  auto env = ParseEnvelope(bytes);
  if (!env) return Error(env.error());
  if (env->type != P2pMessageType::kAnswer) return Error(UV_EINVAL);
  Reader reader(env->body);
  P2pAnswer answer;
  answer.version = env->version;
  answer.flags = env->flags;
  answer.session_id = env->session_id;
  if (!reader.U64(&answer.nonce) || !reader.U8(&answer.modes)) return Error(UV_EINVAL);
  if (!reader.String(kPeerIdLimit, &answer.local_peer_id) ||
      !reader.String(kKeyShareLimit, &answer.key_share)) {
    return Error(UV_EINVAL);
  }
  auto caps = DecodeCapabilities(&reader);
  if (!caps) return Error(caps.error());
  answer.capabilities = std::move(*caps);
  auto candidates = DecodeCandidates(&reader);
  if (!candidates) return Error(candidates.error());
  answer.candidates = std::move(*candidates);
  std::uint8_t accepted = 0;
  if (!reader.U8(&accepted)) return Error(UV_EINVAL);
  if (accepted > kP2pMaxCandidates) return Error(UV_E2BIG);
  answer.accepted_candidate_ids.reserve(accepted);
  for (std::uint8_t i = 0; i < accepted; ++i) {
    std::uint16_t id = 0;
    if (!reader.U16(&id) || id == 0) return Error(UV_EINVAL);
    answer.accepted_candidate_ids.push_back(id);
  }
  if (!reader.I32(&answer.error_code)) return Error(UV_EINVAL);
  auto tlvs = DecodeTlvs(&reader, &answer.extra_tlvs);
  if (!tlvs) return Error(tlvs.error());
  if (answer.session_id == 0) return Error(UV_EINVAL);
  return answer;
}

Result<std::string> EncodeP2pCandidateSignal(const P2pCandidateSignal& signal) {
  auto vf = ValidateEnvelopeFields(signal.version, signal.flags);
  if (!vf) return Error(vf.error());
  if (signal.session_id == 0) return Error(UV_EINVAL);
  std::string body;
  auto c = AppendCandidate(&body, signal.candidate);
  if (!c) return Error(c.error());
  auto tlvs = ValidateTlvs(signal.extra_tlvs);
  if (!tlvs) return Error(tlvs.error());
  EncodeTlvs(&body, signal.extra_tlvs);
  return WrapEnvelope(P2pMessageType::kCandidate, signal.version, signal.flags, signal.session_id,
                      std::move(body));
}

Result<P2pCandidateSignal> DecodeP2pCandidateSignal(std::span<const std::uint8_t> bytes) {
  auto env = ParseEnvelope(bytes);
  if (!env) return Error(env.error());
  if (env->type != P2pMessageType::kCandidate) return Error(UV_EINVAL);
  Reader reader(env->body);
  P2pCandidateSignal signal;
  signal.version = env->version;
  signal.flags = env->flags;
  signal.session_id = env->session_id;
  auto c = DecodeCandidate(&reader);
  if (!c) return Error(c.error());
  signal.candidate = std::move(*c);
  auto tlvs = DecodeTlvs(&reader, &signal.extra_tlvs);
  if (!tlvs) return Error(tlvs.error());
  if (signal.session_id == 0) return Error(UV_EINVAL);
  return signal;
}

Result<std::string> EncodeP2pSelect(const P2pSelect& select) {
  auto vf = ValidateEnvelopeFields(select.version, select.flags);
  if (!vf) return Error(vf.error());
  if (select.session_id == 0 || !ValidDataMode(static_cast<std::uint8_t>(select.mode)) ||
      !ValidTransport(static_cast<std::uint8_t>(select.transport)) ||
      !ValidSecurity(static_cast<std::uint8_t>(select.security))) {
    return Error(UV_EINVAL);
  }
  std::string body;
  AppendU8(&body, static_cast<std::uint8_t>(select.mode));
  AppendU8(&body, static_cast<std::uint8_t>(select.transport));
  AppendU8(&body, static_cast<std::uint8_t>(select.security));
  AppendU32(&body, select.path_id);
  AppendU16(&body, select.local_candidate_id);
  AppendU16(&body, select.remote_candidate_id);
  AppendU8(&body, select.tie_breaker);
  auto tlvs = ValidateTlvs(select.extra_tlvs);
  if (!tlvs) return Error(tlvs.error());
  EncodeTlvs(&body, select.extra_tlvs);
  return WrapEnvelope(P2pMessageType::kSelect, select.version, select.flags, select.session_id,
                      std::move(body));
}

Result<P2pSelect> DecodeP2pSelect(std::span<const std::uint8_t> bytes) {
  auto env = ParseEnvelope(bytes);
  if (!env) return Error(env.error());
  if (env->type != P2pMessageType::kSelect) return Error(UV_EINVAL);
  Reader reader(env->body);
  P2pSelect select;
  select.version = env->version;
  select.flags = env->flags;
  select.session_id = env->session_id;
  std::uint8_t mode = 0, transport = 0, security = 0;
  if (!reader.U8(&mode) || !reader.U8(&transport) || !reader.U8(&security) ||
      !reader.U32(&select.path_id) || !reader.U16(&select.local_candidate_id) ||
      !reader.U16(&select.remote_candidate_id) || !reader.U8(&select.tie_breaker)) {
    return Error(UV_EINVAL);
  }
  if (!ValidDataMode(mode) || !ValidTransport(transport) || !ValidSecurity(security)) {
    return Error(UV_ENOTSUP);
  }
  select.mode = static_cast<P2pDataMode>(mode);
  select.transport = static_cast<P2pTransport>(transport);
  select.security = static_cast<P2pSecurityMode>(security);
  auto tlvs = DecodeTlvs(&reader, &select.extra_tlvs);
  if (!tlvs) return Error(tlvs.error());
  if (select.session_id == 0) return Error(UV_EINVAL);
  return select;
}

Result<std::string> EncodeP2pCommit(const P2pCommit& commit) {
  auto vf = ValidateEnvelopeFields(commit.version, commit.flags);
  if (!vf) return Error(vf.error());
  if (commit.session_id == 0 || !ValidDataMode(static_cast<std::uint8_t>(commit.mode)) ||
      !ValidTransport(static_cast<std::uint8_t>(commit.transport)) ||
      !ValidSecurity(static_cast<std::uint8_t>(commit.security))) {
    return Error(UV_EINVAL);
  }
  std::string body;
  AppendU8(&body, static_cast<std::uint8_t>(commit.mode));
  AppendU8(&body, static_cast<std::uint8_t>(commit.transport));
  AppendU8(&body, static_cast<std::uint8_t>(commit.security));
  AppendU32(&body, commit.path_id);
  AppendU64(&body, commit.conv);
  AppendU32(&body, commit.session_tag);
  auto tlvs = ValidateTlvs(commit.extra_tlvs);
  if (!tlvs) return Error(tlvs.error());
  EncodeTlvs(&body, commit.extra_tlvs);
  return WrapEnvelope(P2pMessageType::kCommit, commit.version, commit.flags, commit.session_id,
                      std::move(body));
}

Result<P2pCommit> DecodeP2pCommit(std::span<const std::uint8_t> bytes) {
  auto env = ParseEnvelope(bytes);
  if (!env) return Error(env.error());
  if (env->type != P2pMessageType::kCommit) return Error(UV_EINVAL);
  Reader reader(env->body);
  P2pCommit commit;
  commit.version = env->version;
  commit.flags = env->flags;
  commit.session_id = env->session_id;
  std::uint8_t mode = 0, transport = 0, security = 0;
  if (!reader.U8(&mode) || !reader.U8(&transport) || !reader.U8(&security) ||
      !reader.U32(&commit.path_id) || !reader.U64(&commit.conv) ||
      !reader.U32(&commit.session_tag)) {
    return Error(UV_EINVAL);
  }
  if (!ValidDataMode(mode) || !ValidTransport(transport) || !ValidSecurity(security)) {
    return Error(UV_ENOTSUP);
  }
  commit.mode = static_cast<P2pDataMode>(mode);
  commit.transport = static_cast<P2pTransport>(transport);
  commit.security = static_cast<P2pSecurityMode>(security);
  auto tlvs = DecodeTlvs(&reader, &commit.extra_tlvs);
  if (!tlvs) return Error(tlvs.error());
  if (commit.session_id == 0) return Error(UV_EINVAL);
  return commit;
}

Result<std::string> EncodeP2pAbort(const P2pAbort& abort) {
  auto vf = ValidateEnvelopeFields(abort.version, abort.flags);
  if (!vf) return Error(vf.error());
  if (abort.session_id == 0 || abort.reason.size() > 512) return Error(UV_EINVAL);
  std::string body;
  AppendU32(&body, static_cast<std::uint32_t>(abort.error_code));
  AppendString(&body, abort.reason);
  auto tlvs = ValidateTlvs(abort.extra_tlvs);
  if (!tlvs) return Error(tlvs.error());
  EncodeTlvs(&body, abort.extra_tlvs);
  return WrapEnvelope(P2pMessageType::kAbort, abort.version, abort.flags, abort.session_id,
                      std::move(body));
}

Result<P2pAbort> DecodeP2pAbort(std::span<const std::uint8_t> bytes) {
  auto env = ParseEnvelope(bytes);
  if (!env) return Error(env.error());
  if (env->type != P2pMessageType::kAbort) return Error(UV_EINVAL);
  Reader reader(env->body);
  P2pAbort abort;
  abort.version = env->version;
  abort.flags = env->flags;
  abort.session_id = env->session_id;
  if (!reader.I32(&abort.error_code) || !reader.String(512, &abort.reason)) {
    return Error(UV_EINVAL);
  }
  auto tlvs = DecodeTlvs(&reader, &abort.extra_tlvs);
  if (!tlvs) return Error(tlvs.error());
  if (abort.session_id == 0) return Error(UV_EINVAL);
  return abort;
}

Result<std::string> EncodeP2pMessage(const P2pNegotiationMessage& message) {
  return std::visit(
      [](const auto& value) -> Result<std::string> {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, P2pOffer>) return EncodeP2pOffer(value);
        else if constexpr (std::is_same_v<T, P2pAnswer>) return EncodeP2pAnswer(value);
        else if constexpr (std::is_same_v<T, P2pCandidateSignal>) {
          return EncodeP2pCandidateSignal(value);
        } else if constexpr (std::is_same_v<T, P2pSelect>) return EncodeP2pSelect(value);
        else if constexpr (std::is_same_v<T, P2pCommit>) return EncodeP2pCommit(value);
        else return EncodeP2pAbort(value);
      },
      message);
}

Result<P2pNegotiationMessage> DecodeP2pMessage(std::span<const std::uint8_t> bytes) {
  auto type = PeekP2pMessageType(bytes);
  if (!type) return Error(type.error());
  switch (*type) {
    case P2pMessageType::kOffer: {
      auto value = DecodeP2pOffer(bytes);
      if (!value) return Error(value.error());
      return P2pNegotiationMessage{std::move(*value)};
    }
    case P2pMessageType::kAnswer: {
      auto value = DecodeP2pAnswer(bytes);
      if (!value) return Error(value.error());
      return P2pNegotiationMessage{std::move(*value)};
    }
    case P2pMessageType::kCandidate: {
      auto value = DecodeP2pCandidateSignal(bytes);
      if (!value) return Error(value.error());
      return P2pNegotiationMessage{std::move(*value)};
    }
    case P2pMessageType::kSelect: {
      auto value = DecodeP2pSelect(bytes);
      if (!value) return Error(value.error());
      return P2pNegotiationMessage{std::move(*value)};
    }
    case P2pMessageType::kCommit: {
      auto value = DecodeP2pCommit(bytes);
      if (!value) return Error(value.error());
      return P2pNegotiationMessage{std::move(*value)};
    }
    case P2pMessageType::kAbort: {
      auto value = DecodeP2pAbort(bytes);
      if (!value) return Error(value.error());
      return P2pNegotiationMessage{std::move(*value)};
    }
  }
  return Error(UV_ENOTSUP);
}

Result<P2pMessageType> PeekP2pMessageType(std::span<const std::uint8_t> bytes) {
  if (bytes.size() < kEnvelopeHeader) return Error(UV_EINVAL);
  if (std::memcmp(bytes.data(), kMagic, sizeof(kMagic)) != 0) return Error(UV_EINVAL);
  if (bytes[4] != kP2pNegotiationVersion) return Error(UV_ENOTSUP);
  const std::uint8_t type = bytes[5];
  if (type < static_cast<std::uint8_t>(P2pMessageType::kOffer) ||
      type > static_cast<std::uint8_t>(P2pMessageType::kAbort)) {
    return Error(UV_ENOTSUP);
  }
  return static_cast<P2pMessageType>(type);
}

bool IsP2pNegotiationMessage(std::span<const std::uint8_t> bytes) noexcept {
  return bytes.size() >= 4 && std::memcmp(bytes.data(), kMagic, sizeof(kMagic)) == 0;
}

Result<std::string> EncodeP2pTranscript(const P2pOffer& offer, const P2pAnswer& answer,
                                        const P2pSelect& select, const P2pCommit& commit) {
  auto eo = EncodeP2pOffer(offer);
  if (!eo) return Error(eo.error());
  auto ea = EncodeP2pAnswer(answer);
  if (!ea) return Error(ea.error());
  auto es = EncodeP2pSelect(select);
  if (!es) return Error(es.error());
  auto ec = EncodeP2pCommit(commit);
  if (!ec) return Error(ec.error());
  constexpr std::string_view kDomain = "uvpp-p2p-transcript/1";
  std::string out(kDomain);
  AppendU16(&out, static_cast<std::uint16_t>(kDomain.size()));
  for (const std::string* part : {&*eo, &*ea, &*es, &*ec}) {
    AppendU32(&out, static_cast<std::uint32_t>(part->size()));
    out.append(*part);
  }
  return out;
}

P2pNegotiationMachine::P2pNegotiationMachine(std::uint64_t session_id, bool initiator,
                                             P2pNegotiationTimeouts timeouts)
    : session_id_(session_id), initiator_(initiator), timeouts_(timeouts) {
  created_ms_ = MonotonicNanos() / 1'000'000ull;
  deadline_ms_ = created_ms_ + static_cast<std::uint64_t>(timeouts_.handshake.count());
  phase_deadline_ms_ = created_ms_ + static_cast<std::uint64_t>(timeouts_.offer_answer.count());
}

Result<std::shared_ptr<P2pNegotiationMachine>> P2pNegotiationMachine::Create(
    std::uint64_t session_id, bool initiator, P2pNegotiationTimeouts timeouts) {
  if (session_id == 0) return Error(UV_EINVAL);
  if (timeouts.offer_answer.count() <= 0 || timeouts.committing.count() <= 0 ||
      timeouts.handshake.count() <= 0) {
    return Error(UV_EINVAL);
  }
  return std::shared_ptr<P2pNegotiationMachine>(
      new P2pNegotiationMachine(session_id, initiator, timeouts));
}

bool P2pNegotiationMachine::terminal() const noexcept {
  return state_ == P2pNegotiationState::kFailed || state_ == P2pNegotiationState::kClosed ||
         state_ == P2pNegotiationState::kCommitted;
}

P2pTransition P2pNegotiationMachine::Make(P2pTransitionKind kind) const noexcept {
  if (observer_ && kind == P2pTransitionKind::kAccepted) {
    P2pObservedEvent phase;
    phase.type = P2pObservedEventType::kNegotiationPhase;
    phase.success = state_ != P2pNegotiationState::kFailed &&
                    state_ != P2pNegotiationState::kClosed;
    phase.value = static_cast<std::uint32_t>(state_);
    phase.status = last_error_;
    EmitP2pEvent(observer_, phase);
    if (state_ == P2pNegotiationState::kSelected && select_) {
      P2pObservedEvent selected;
      selected.type = P2pObservedEventType::kNegotiationSelectedMode;
      selected.success = true;
      selected.value = static_cast<std::uint32_t>(select_->mode);
      selected.target = static_cast<std::uint32_t>(select_->security);
      EmitP2pEvent(observer_, selected);
    }
  }
  return P2pTransition{kind, state_};
}

void P2pNegotiationMachine::TouchDeadline(std::chrono::milliseconds phase) {
  const std::uint64_t now = MonotonicNanos() / 1'000'000ull;
  const std::uint64_t phase_deadline = now + static_cast<std::uint64_t>(phase.count());
  phase_deadline_ms_ = std::min(deadline_ms_, phase_deadline);
}

bool P2pNegotiationMachine::HasOfferCandidate(std::uint16_t id) const noexcept {
  if (!offer_) return false;
  for (const auto& c : offer_->candidates) {
    if (c.id == id) return true;
  }
  return false;
}

bool P2pNegotiationMachine::HasAnswerCandidate(std::uint16_t id) const noexcept {
  if (!answer_) return false;
  for (const auto& c : answer_->candidates) {
    if (c.id == id) return true;
  }
  return false;
}

Result<P2pTransition> P2pNegotiationMachine::SendOffer(const P2pOffer& offer) {
  if (!initiator_) return Error(UV_EPERM);
  if (offer.version != kP2pNegotiationVersion) return Error(UV_ENOTSUP);
  if (offer.session_id != session_id_ || offer.session_id == 0) return Error(UV_EINVAL);
  if (state_ != P2pNegotiationState::kIdle) return Error(UV_EPROTO);
  offer_ = offer;
  state_ = P2pNegotiationState::kOfferSent;
  TouchDeadline(timeouts_.offer_answer);
  return Make(P2pTransitionKind::kAccepted);
}

Result<P2pTransition> P2pNegotiationMachine::ReceiveOffer(const P2pOffer& offer) {
  if (initiator_) return Error(UV_EPERM);
  if (offer.version != kP2pNegotiationVersion) return Error(UV_ENOTSUP);
  if (offer.session_id != session_id_ || offer.session_id == 0) return Error(UV_EINVAL);
  if (state_ == P2pNegotiationState::kOfferReceived ||
      state_ == P2pNegotiationState::kAnswerSent || state_ == P2pNegotiationState::kSelected ||
      state_ == P2pNegotiationState::kCommitted) {
    if (offer_ && offer_->session_id == offer.session_id && offer_->nonce == offer.nonce) {
      return Make(P2pTransitionKind::kDuplicate);
    }
    return Error(UV_EPROTO);
  }
  if (state_ != P2pNegotiationState::kIdle) return Error(UV_EPROTO);
  offer_ = offer;
  state_ = P2pNegotiationState::kOfferReceived;
  TouchDeadline(timeouts_.offer_answer);
  return Make(P2pTransitionKind::kAccepted);
}

Result<P2pTransition> P2pNegotiationMachine::SendAnswer(const P2pAnswer& answer) {
  if (initiator_) return Error(UV_EPERM);
  if (answer.version != kP2pNegotiationVersion) return Error(UV_ENOTSUP);
  if (answer.session_id != session_id_ || answer.session_id == 0) return Error(UV_EINVAL);
  if (!offer_ || answer.nonce != offer_->nonce) return Error(UV_EPROTO);
  if (state_ != P2pNegotiationState::kOfferReceived) return Error(UV_EPROTO);
  answer_ = answer;
  state_ = P2pNegotiationState::kAnswerSent;
  TouchDeadline(timeouts_.committing);
  return Make(P2pTransitionKind::kAccepted);
}

Result<P2pTransition> P2pNegotiationMachine::ReceiveAnswer(const P2pAnswer& answer) {
  if (!initiator_) return Error(UV_EPERM);
  if (answer.version != kP2pNegotiationVersion) return Error(UV_ENOTSUP);
  if (answer.session_id != session_id_ || answer.session_id == 0) return Error(UV_EINVAL);
  if (!offer_ || answer.nonce != offer_->nonce) return Error(UV_EPROTO);
  if (state_ == P2pNegotiationState::kAnswerReceived || state_ == P2pNegotiationState::kSelected ||
      state_ == P2pNegotiationState::kCommitted) {
    if (answer_ && answer_->nonce == answer.nonce) return Make(P2pTransitionKind::kDuplicate);
    return Error(UV_EPROTO);
  }
  if (state_ != P2pNegotiationState::kOfferSent) return Error(UV_EPROTO);
  answer_ = answer;
  state_ = P2pNegotiationState::kAnswerReceived;
  TouchDeadline(timeouts_.committing);
  return Make(P2pTransitionKind::kAccepted);
}

Result<P2pTransition> P2pNegotiationMachine::ReceiveCandidate(
    const P2pCandidateSignal& candidate) {
  if (candidate.version != kP2pNegotiationVersion) return Error(UV_ENOTSUP);
  if (candidate.session_id != session_id_ || candidate.session_id == 0) return Error(UV_EINVAL);
  if (state_ == P2pNegotiationState::kFailed || state_ == P2pNegotiationState::kClosed) {
    return Error(UV_EPROTO);
  }
  if (state_ == P2pNegotiationState::kIdle) return Error(UV_EPROTO);
  return Make(P2pTransitionKind::kAccepted);
}

Result<P2pTransition> P2pNegotiationMachine::SendSelect(const P2pSelect& select) {
  if (!initiator_) return Error(UV_EPERM);
  if (select.version != kP2pNegotiationVersion) return Error(UV_ENOTSUP);
  if (select.session_id != session_id_ || select.session_id == 0) return Error(UV_EINVAL);
  if (state_ != P2pNegotiationState::kAnswerReceived) return Error(UV_EPROTO);
  if (!offer_ || !answer_) return Error(UV_EPROTO);
  if (select.mode == P2pDataMode::kNone) return Error(UV_ENOTSUP);
  if (!HasOfferCandidate(select.local_candidate_id) ||
      !HasAnswerCandidate(select.remote_candidate_id)) {
    return Error(UV_EINVAL);
  }
  const std::uint32_t expected =
      (static_cast<std::uint32_t>(select.local_candidate_id) << 16) |
      select.remote_candidate_id;
  if (select.path_id != expected) return Error(UV_EINVAL);
  select_ = select;
  state_ = P2pNegotiationState::kSelected;
  TouchDeadline(timeouts_.committing);
  return Make(P2pTransitionKind::kAccepted);
}

Result<P2pTransition> P2pNegotiationMachine::ReceiveSelect(const P2pSelect& select) {
  if (initiator_) return Error(UV_EPERM);
  if (select.version != kP2pNegotiationVersion) return Error(UV_ENOTSUP);
  if (select.session_id != session_id_ || select.session_id == 0) return Error(UV_EINVAL);
  if (state_ == P2pNegotiationState::kSelected || state_ == P2pNegotiationState::kCommitted) {
    if (select_ && select_->path_id == select.path_id && select_->mode == select.mode) {
      return Make(P2pTransitionKind::kDuplicate);
    }
    return Error(UV_EPROTO);
  }
  if (state_ != P2pNegotiationState::kAnswerSent) return Error(UV_EPROTO);
  if (!offer_ || !answer_) return Error(UV_EPROTO);
  if (select.mode == P2pDataMode::kNone) return Error(UV_ENOTSUP);
  if (!HasOfferCandidate(select.local_candidate_id) ||
      !HasAnswerCandidate(select.remote_candidate_id)) {
    return Error(UV_EINVAL);
  }
  const std::uint32_t expected =
      (static_cast<std::uint32_t>(select.local_candidate_id) << 16) |
      select.remote_candidate_id;
  if (select.path_id != expected) return Error(UV_EINVAL);
  select_ = select;
  state_ = P2pNegotiationState::kSelected;
  TouchDeadline(timeouts_.committing);
  return Make(P2pTransitionKind::kAccepted);
}

Result<P2pTransition> P2pNegotiationMachine::SendCommit(const P2pCommit& commit) {
  if (initiator_) return Error(UV_EPERM);
  if (commit.version != kP2pNegotiationVersion) return Error(UV_ENOTSUP);
  if (commit.session_id != session_id_ || commit.session_id == 0) return Error(UV_EINVAL);
  if (state_ != P2pNegotiationState::kSelected || !select_) return Error(UV_EPROTO);
  if (commit.path_id != select_->path_id || commit.mode != select_->mode ||
      commit.transport != select_->transport || commit.security != select_->security) {
    return Error(UV_EINVAL);
  }
  commit_ = commit;
  state_ = P2pNegotiationState::kCommitted;
  return Make(P2pTransitionKind::kAccepted);
}

Result<P2pTransition> P2pNegotiationMachine::ReceiveCommit(const P2pCommit& commit) {
  if (!initiator_) return Error(UV_EPERM);
  if (commit.version != kP2pNegotiationVersion) return Error(UV_ENOTSUP);
  if (commit.session_id != session_id_ || commit.session_id == 0) return Error(UV_EINVAL);
  if (state_ == P2pNegotiationState::kCommitted) {
    if (commit_ && commit_->path_id == commit.path_id && commit_->conv == commit.conv &&
        commit_->session_tag == commit.session_tag) {
      return Make(P2pTransitionKind::kDuplicate);
    }
    return Error(UV_EPROTO);
  }
  if (state_ != P2pNegotiationState::kSelected || !select_) return Error(UV_EPROTO);
  if (commit.path_id != select_->path_id || commit.mode != select_->mode ||
      commit.transport != select_->transport || commit.security != select_->security) {
    return Error(UV_EINVAL);
  }
  commit_ = commit;
  state_ = P2pNegotiationState::kCommitted;
  return Make(P2pTransitionKind::kAccepted);
}

Result<P2pTransition> P2pNegotiationMachine::ReceiveAbort(const P2pAbort& abort) {
  if (abort.version != kP2pNegotiationVersion) return Error(UV_ENOTSUP);
  if (abort.session_id != session_id_ || abort.session_id == 0) return Error(UV_EINVAL);
  if (state_ == P2pNegotiationState::kFailed || state_ == P2pNegotiationState::kClosed) {
    return Make(P2pTransitionKind::kDuplicate);
  }
  last_error_ = abort.error_code != 0 ? abort.error_code : UV_ECANCELED;
  state_ = P2pNegotiationState::kFailed;
  return Make(P2pTransitionKind::kAccepted);
}

Result<P2pTransition> P2pNegotiationMachine::Cancel() {
  if (state_ == P2pNegotiationState::kClosed) return Make(P2pTransitionKind::kDuplicate);
  if (state_ == P2pNegotiationState::kCommitted) return Error(UV_EPROTO);
  last_error_ = UV_ECANCELED;
  state_ = P2pNegotiationState::kClosed;
  return Make(P2pTransitionKind::kAccepted);
}

Result<P2pTransition> P2pNegotiationMachine::Expire(std::uint64_t now_ms) {
  if (state_ == P2pNegotiationState::kCommitted || state_ == P2pNegotiationState::kFailed ||
      state_ == P2pNegotiationState::kClosed) {
    return Make(P2pTransitionKind::kIgnored);
  }
  if (now_ms >= deadline_ms_ || now_ms >= phase_deadline_ms_) {
    last_error_ = UV_ETIMEDOUT;
    state_ = P2pNegotiationState::kFailed;
    return Make(P2pTransitionKind::kAccepted);
  }
  return Make(P2pTransitionKind::kIgnored);
}

}  // namespace uvpp
