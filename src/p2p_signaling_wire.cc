// uvpp - Protobuf signaling messages and bounded fragmentation (v4.08).
// SPDX-License-Identifier: MIT

#include <uvpp/p2p_signaling_wire.h>

#if defined(UVPP_HAS_P2P_NEGOTIATION) && UVPP_HAS_P2P_NEGOTIATION && \
    defined(UVPP_HAS_P2P_PROTOBUF_WIRE) && UVPP_HAS_P2P_PROTOBUF_WIRE

#include <uv.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <limits>
#include <utility>

namespace uvpp {
namespace {

constexpr std::size_t kMaxField = 2048;

void AppendU16(std::string* out, std::uint16_t v) {
  out->push_back(static_cast<char>(v & 0xFF));
  out->push_back(static_cast<char>((v >> 8) & 0xFF));
}

Result<void> ValidateTlvs(const std::vector<P2pTlv>& tlvs) {
  if (tlvs.size() > kP2pMaxExtraTlvs) return Error(UV_E2BIG);
  for (const auto& tlv : tlvs) {
    if (tlv.value.size() > kP2pMaxTlvValue) return Error(UV_E2BIG);
    if ((tlv.flags & kP2pTlvFlagCritical) != 0) return Error(UV_ENOTSUP);
  }
  return Result<void>{};
}

std::string EncodeTlvBlob(const std::vector<P2pTlv>& input) {
  std::vector<P2pTlv> tlvs = input;
  std::sort(tlvs.begin(), tlvs.end(), [](const P2pTlv& a, const P2pTlv& b) {
    if (a.id != b.id) return a.id < b.id;
    if (a.flags != b.flags) return a.flags < b.flags;
    return a.value < b.value;
  });
  std::string out;
  AppendU16(&out, static_cast<std::uint16_t>(tlvs.size()));
  for (const auto& tlv : tlvs) {
    AppendU16(&out, tlv.id);
    AppendU16(&out, tlv.flags);
    AppendU16(&out, static_cast<std::uint16_t>(tlv.value.size()));
    out.append(tlv.value);
  }
  return out;
}

Result<void> DecodeTlvBlob(std::span<const std::uint8_t> bytes, std::vector<P2pTlv>* out) {
  if (bytes.size() < 2) return Error(UV_EINVAL);
  const std::size_t count = static_cast<std::size_t>(bytes[0]) | (bytes[1] << 8);
  if (count > kP2pMaxExtraTlvs) return Error(UV_E2BIG);
  std::size_t pos = 2;
  out->clear();
  out->reserve(count);
  for (std::size_t i = 0; i < count; ++i) {
    if (bytes.size() - pos < 6) return Error(UV_EINVAL);
    P2pTlv tlv;
    tlv.id = static_cast<std::uint16_t>(bytes[pos] | (bytes[pos + 1] << 8));
    tlv.flags = static_cast<std::uint16_t>(bytes[pos + 2] | (bytes[pos + 3] << 8));
    const std::size_t len = static_cast<std::size_t>(bytes[pos + 4] | (bytes[pos + 5] << 8));
    pos += 6;
    if (len > kP2pMaxTlvValue || bytes.size() - pos < len) return Error(UV_E2BIG);
    if ((tlv.flags & kP2pTlvFlagCritical) != 0) return Error(UV_ENOTSUP);
    tlv.value.assign(reinterpret_cast<const char*>(bytes.data() + pos), len);
    pos += len;
    out->push_back(std::move(tlv));
  }
  if (pos != bytes.size()) return Error(UV_EINVAL);
  return Result<void>{};
}

Result<void> WriteCandidate(ProtoWriter* parent, std::uint32_t field,
                            const P2pCandidate& candidate) {
  if (candidate.id == 0 || candidate.endpoint.valid() == false) return Error(UV_EINVAL);
  ProtoWriter inner(256);
  auto w = inner.WriteVarint(1, candidate.id);
  if (!w) return w;
  const Endpoint& ep = candidate.endpoint;
  const auto family = ep.family();
  if (family != AF_INET && family != AF_INET6) return Error(UV_EINVAL);
  ProtoWriter endpoint(64);
  w = endpoint.WriteVarint(1, static_cast<std::uint64_t>(family == AF_INET ? 4 : 6));
  if (!w) return w;
  w = endpoint.WriteVarint(2, ep.port());
  if (!w) return w;
  std::uint8_t addr[16]{};
  std::size_t addr_len = 0;
  if (family == AF_INET) {
    const auto* sin = reinterpret_cast<const sockaddr_in*>(ep.raw());
    std::memcpy(addr, &sin->sin_addr, 4);
    addr_len = 4;
  } else {
    const auto* sin6 = reinterpret_cast<const sockaddr_in6*>(ep.raw());
    std::memcpy(addr, &sin6->sin6_addr, 16);
    addr_len = 16;
  }
  w = endpoint.WriteBytes(3, std::span<const std::uint8_t>(addr, addr_len));
  if (!w) return w;
  auto ep_bytes = endpoint.bytes();
  w = inner.WriteBytes(2, std::span<const std::uint8_t>(
                             reinterpret_cast<const std::uint8_t*>(ep_bytes.data()),
                             ep_bytes.size()));
  if (!w) return w;
  w = inner.WriteVarint(3, candidate.priority);
  if (!w) return w;
  w = inner.WriteVarint(4, candidate.transport_mask);
  if (!w) return w;
  w = inner.WriteVarint(5, static_cast<std::uint8_t>(candidate.reachability));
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

Result<Endpoint> ReadEndpoint(std::span<const std::uint8_t> bytes) {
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
      if (*v != 4 && *v != 6) return Error(UV_EINVAL);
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
    } else {
      auto skip = reader.SkipField(type);
      if (!skip) return Error(skip.error());
    }
  }
  if ((family == 4 && addr_len != 4) || (family == 6 && addr_len != 16) || family == 0 ||
      !has_port) {
    return Error(UV_EINVAL);
  }
  char text[64]{};
  int rc = uv_inet_ntop(family == 4 ? AF_INET : AF_INET6, addr, text, sizeof(text));
  if (rc != 0) return Error(rc);
  Endpoint ep;
  rc = family == 4 ? Endpoint::ParseIpv4(text, static_cast<unsigned short>(port), &ep)
                   : Endpoint::ParseIpv6(text, static_cast<unsigned short>(port), &ep);
  if (rc != 0 || !ep.valid()) return Error(rc != 0 ? rc : UV_EINVAL);
  return ep;
}

Result<P2pCandidate> ReadCandidate(std::span<const std::uint8_t> bytes) {
  ProtoReader reader(bytes);
  P2pCandidate candidate;
  bool has_ep = false;
  for (;;) {
    std::uint32_t field = 0;
    ProtoWireType type{};
    auto tag = reader.ReadTag(&field, &type);
    if (IsError(tag, UV_EOF)) break;
    if (!tag) return Error(tag.error());
    if (field == 2 && type == ProtoWireType::kLengthDelimited) {
      auto b = reader.ReadBytes();
      if (!b) return Error(b.error());
      auto ep = ReadEndpoint(*b);
      if (!ep) return Error(ep.error());
      candidate.endpoint = *ep;
      has_ep = true;
    } else if (type == ProtoWireType::kVarint) {
      auto v = reader.ReadVarint();
      if (!v) return Error(v.error());
      switch (field) {
        case 1:
          if (*v == 0 || *v > 0xFFFFu) return Error(UV_EINVAL);
          candidate.id = static_cast<std::uint16_t>(*v);
          break;
        case 3:
          if (*v > 0xFFFFFFFFu) return Error(UV_EINVAL);
          candidate.priority = static_cast<std::uint32_t>(*v);
          break;
        case 4:
          if (*v > 0xFFu) return Error(UV_EINVAL);
          candidate.transport_mask = static_cast<std::uint8_t>(*v);
          break;
        case 5:
          if (*v < 1 || *v > 4) return Error(UV_EINVAL);
          candidate.reachability = static_cast<P2pReachability>(*v);
          break;
        case 6:
          if (*v > 1) return Error(UV_EINVAL);
          candidate.direct_public = *v == 1;
          break;
        case 7:
          if (*v > 0xFFFFu) return Error(UV_EINVAL);
          candidate.relay_cost = static_cast<std::uint16_t>(*v);
          break;
        case 8:
          if (*v > 0xFFFFu) return Error(UV_EINVAL);
          candidate.latency_ms = static_cast<std::uint16_t>(*v);
          break;
        case 9:
          if (*v > 0xFFFFu) return Error(UV_EINVAL);
          candidate.loss_permille = static_cast<std::uint16_t>(*v);
          break;
        default:
          break;
      }
    } else {
      auto skip = reader.SkipField(type);
      if (!skip) return Error(skip.error());
    }
  }
  if (candidate.id == 0 || !has_ep) return Error(UV_EINVAL);
  return candidate;
}

Result<std::string> EncodeEnvelope(std::uint32_t message_id, std::uint32_t fragment_index,
                                   std::uint32_t fragment_count,
                                   std::span<const std::uint8_t> chunk) {
  if (message_id == 0 || fragment_count == 0 || fragment_index >= fragment_count) {
    return Error(UV_EINVAL);
  }
  ProtoWriter envelope(kUvnpMaxSignalingBytes - kUvnpHeaderBytes);
  auto w = envelope.WriteVarint(1, message_id);
  if (!w) return Error(w.error());
  w = envelope.WriteVarint(2, fragment_index);
  if (!w) return Error(w.error());
  w = envelope.WriteVarint(3, fragment_count);
  if (!w) return Error(w.error());
  w = envelope.WriteBytes(4, chunk);
  if (!w) return Error(w.error());
  return envelope.TakeBytes();
}

}  // namespace

Result<std::string> EncodeP2pSignalingMessage(const P2pSignalingMessage& message) {
  const auto kind = static_cast<std::uint8_t>(message.kind);
  if (kind < 1 || kind > 9) return Error(UV_EINVAL);
  if (message.session_id == 0) return Error(UV_EINVAL);
  if (message.peer_id.size() > kMaxField || message.token.size() > kMaxField ||
      message.resource_id.size() > kMaxField || message.payload.size() > kMaxField) {
    return Error(UV_E2BIG);
  }
  if (message.has_candidate && message.kind != P2pSignalingKind::kCandidate) {
    return Error(UV_EINVAL);
  }
  auto tlv_ok = ValidateTlvs(message.extra_tlvs);
  if (!tlv_ok) return Error(tlv_ok.error());
  ProtoWriter w(kP2pSignalingMaxMessageBytes);
  auto rc = w.WriteVarint(1, kind);
  if (!rc) return Error(rc.error());
  rc = w.WriteVarint(2, message.session_id);
  if (!rc) return Error(rc.error());
  if (!message.peer_id.empty()) {
    rc = w.WriteString(3, message.peer_id);
    if (!rc) return Error(rc.error());
  }
  if (!message.token.empty()) {
    rc = w.WriteString(4, message.token);
    if (!rc) return Error(rc.error());
  }
  if (message.kind == P2pSignalingKind::kCandidate) {
    if (!message.has_candidate) return Error(UV_EINVAL);
    rc = WriteCandidate(&w, 5, message.candidate);
    if (!rc) return Error(rc.error());
  }
  if (!message.extra_tlvs.empty()) {
    const std::string blob = EncodeTlvBlob(message.extra_tlvs);
    rc = w.WriteBytes(6, std::span<const std::uint8_t>(
                             reinterpret_cast<const std::uint8_t*>(blob.data()), blob.size()));
    if (!rc) return Error(rc.error());
  }
  if (!message.payload.empty()) {
    rc = w.WriteString(7, message.payload);
    if (!rc) return Error(rc.error());
  }
  if (!message.resource_id.empty()) {
    rc = w.WriteString(8, message.resource_id);
    if (!rc) return Error(rc.error());
  }
  return w.TakeBytes();
}

Result<P2pSignalingMessage> DecodeP2pSignalingMessage(std::span<const std::uint8_t> bytes) {
  if (bytes.size() > kP2pSignalingMaxMessageBytes) return Error(UV_E2BIG);
  ProtoReader reader(bytes);
  P2pSignalingMessage message;
  bool has_kind = false;
  for (;;) {
    std::uint32_t field = 0;
    ProtoWireType type{};
    auto tag = reader.ReadTag(&field, &type);
    if (IsError(tag, UV_EOF)) break;
    if (!tag) return Error(tag.error());
    if (field == 5 && type == ProtoWireType::kLengthDelimited) {
      auto b = reader.ReadBytes();
      if (!b) return Error(b.error());
      auto c = ReadCandidate(*b);
      if (!c) return Error(c.error());
      message.candidate = *c;
      message.has_candidate = true;
    } else if (field == 6 && type == ProtoWireType::kLengthDelimited) {
      auto b = reader.ReadBytes();
      if (!b) return Error(b.error());
      auto d = DecodeTlvBlob(*b, &message.extra_tlvs);
      if (!d) return Error(d.error());
    } else if (type == ProtoWireType::kLengthDelimited) {
      auto b = reader.ReadBytes();
      if (!b) return Error(b.error());
      if (b->size() > kMaxField) return Error(UV_E2BIG);
      std::string value(reinterpret_cast<const char*>(b->data()), b->size());
      if (field == 3) message.peer_id = std::move(value);
      else if (field == 4) message.token = std::move(value);
      else if (field == 7) message.payload = std::move(value);
      else if (field == 8) message.resource_id = std::move(value);
      else {
        // unknown optional field skipped (already consumed)
      }
    } else if (type == ProtoWireType::kVarint) {
      auto v = reader.ReadVarint();
      if (!v) return Error(v.error());
      if (field == 1) {
        if (*v < 1 || *v > 9) return Error(UV_EINVAL);
        message.kind = static_cast<P2pSignalingKind>(*v);
        has_kind = true;
      } else if (field == 2) {
        if (*v == 0) return Error(UV_EINVAL);
        message.session_id = *v;
      }
    } else {
      auto skip = reader.SkipField(type);
      if (!skip) return Error(skip.error());
    }
  }
  if (!has_kind || message.session_id == 0) return Error(UV_EINVAL);
  if (message.kind == P2pSignalingKind::kCandidate && !message.has_candidate) {
    return Error(UV_EINVAL);
  }
  return message;
}

Result<std::string> EncodeP2pSignalingFragment(std::uint64_t session_id,
                                               std::uint32_t message_id,
                                               std::uint32_t fragment_index,
                                               std::uint32_t fragment_count,
                                               std::span<const std::uint8_t> chunk) {
  if (session_id == 0) return Error(UV_EINVAL);
  auto body = EncodeEnvelope(message_id, fragment_index, fragment_count, chunk);
  if (!body) return Error(body.error());
  return EncodeUvnpPacket(UvnpMsgType::kSignalingFirst, session_id, kUvnpFlagProtobuf,
                          std::span<const std::uint8_t>(
                              reinterpret_cast<const std::uint8_t*>(body->data()),
                              body->size()));
}

Result<std::vector<std::string>> FragmentP2pSignalingMessage(
    std::uint64_t session_id, const P2pSignalingMessage& message,
    P2pSignalingFragmentOptions options) {
  if (session_id == 0) return Error(UV_EINVAL);
  P2pSignalingMessage copy = message;
  copy.session_id = session_id;
  auto inner = EncodeP2pSignalingMessage(copy);
  if (!inner) return Error(inner.error());
  if (options.max_chunk_bytes == 0) return Error(UV_EINVAL);
  // Envelope overhead beyond chunk: header 20 + message_id/index/count tags
  // (3 * (1+5) worst) + chunk tag (1+3 len) => keep a conservative 48B reserve.
  const std::size_t hard_chunk_max = kUvnpMaxSignalingBytes - kUvnpHeaderBytes - 48;
  const std::size_t chunk_max = std::min(options.max_chunk_bytes, hard_chunk_max);
  if (chunk_max == 0) return Error(UV_EINVAL);
  const std::size_t fragments = (inner->size() + chunk_max - 1) / chunk_max;
  if (fragments == 0 || fragments > kP2pSignalingMaxFragments) return Error(UV_E2BIG);
  std::uint32_t message_id = options.message_id;
  if (message_id == 0) {
    static std::atomic<std::uint32_t> next{1};
    message_id = next.fetch_add(1, std::memory_order_relaxed);
    if (message_id == 0) message_id = next.fetch_add(1, std::memory_order_relaxed);
  }
  std::vector<std::string> packets;
  packets.reserve(fragments);
  for (std::size_t i = 0; i < fragments; ++i) {
    const std::size_t offset = i * chunk_max;
    const std::size_t len = std::min(chunk_max, inner->size() - offset);
    auto packet = EncodeP2pSignalingFragment(
        session_id, message_id, static_cast<std::uint32_t>(i),
        static_cast<std::uint32_t>(fragments),
        std::span<const std::uint8_t>(
            reinterpret_cast<const std::uint8_t*>(inner->data() + offset), len));
    if (!packet) return Error(packet.error());
    packets.push_back(std::move(*packet));
  }
  return packets;
}

P2pSignalingReassembler::P2pSignalingReassembler(std::size_t max_message_bytes,
                                                 std::size_t max_fragments,
                                                 std::size_t max_pending)
    : max_message_bytes_(max_message_bytes),
      max_fragments_(max_fragments),
      max_pending_(max_pending) {}

Result<std::optional<P2pSignalingMessage>> P2pSignalingReassembler::AddPacket(
    std::span<const std::uint8_t> packet) {
  auto hdr = ParseUvnpHeader(packet);
  if (!hdr) return Error(hdr.error());
  if (hdr->version != kUvnpVersion2 ||
      !UvnpIsSignalingMsgType(hdr->type) ||
      (hdr->flags & kUvnpFlagProtobuf) == 0) {
    return Error(UV_EINVAL);
  }
  const bool critical = (hdr->flags & kUvnpFlagCritical) != 0;
  ProtoReader reader(packet.subspan(kUvnpHeaderBytes));
  std::uint32_t message_id = 0;
  std::uint32_t fragment_index = 0;
  std::uint32_t fragment_count = 0;
  bool has_index = false;
  bool has_count = false;
  bool has_chunk = false;
  std::string chunk;
  for (;;) {
    std::uint32_t field = 0;
    ProtoWireType type{};
    auto tag = reader.ReadTag(&field, &type);
    if (IsError(tag, UV_EOF)) break;
    if (!tag) return Error(tag.error());
    if (field == 4 && type == ProtoWireType::kLengthDelimited) {
      auto b = reader.ReadBytes();
      if (!b) return Error(b.error());
      chunk.assign(reinterpret_cast<const char*>(b->data()), b->size());
      has_chunk = true;
    } else if (type == ProtoWireType::kVarint) {
      auto v = reader.ReadVarint();
      if (!v) return Error(v.error());
      if (field == 1) {
        if (*v == 0 || *v > 0xFFFFFFFFu) return Error(UV_EINVAL);
        message_id = static_cast<std::uint32_t>(*v);
      } else if (field == 2) {
        if (*v > 0xFFFFFFFFu) return Error(UV_EINVAL);
        fragment_index = static_cast<std::uint32_t>(*v);
        has_index = true;
      } else if (field == 3) {
        if (*v == 0 || *v > max_fragments_) return Error(UV_E2BIG);
        fragment_count = static_cast<std::uint32_t>(*v);
        has_count = true;
      } else if (critical) {
        return Error(UV_ENOTSUP);
      }
    } else {
      if (critical) return Error(UV_ENOTSUP);
      auto skip = reader.SkipField(type);
      if (!skip) return Error(skip.error());
    }
  }
  if (message_id == 0 || !has_index || !has_count || !has_chunk ||
      fragment_index >= fragment_count) {
    return Error(UV_EINVAL);
  }
  const Key key{hdr->session_id, message_id};
  auto it = pending_.find(key);
  if (it == pending_.end()) {
    if (pending_.size() >= max_pending_) return Error(UV_E2BIG);
    Pending fresh;
    fresh.fragment_count = fragment_count;
    fresh.chunks.resize(fragment_count);
    it = pending_.emplace(key, std::move(fresh)).first;
  }
  Pending& state = it->second;
  if (state.fragment_count != fragment_count) {
    pending_.erase(it);
    return Error(UV_EINVAL);
  }
  // Our encoder never emits empty chunks; an empty chunk is rejected so an
  // empty slot unambiguously means "fragment not received yet".
  if (chunk.empty()) {
    pending_.erase(it);
    return Error(UV_EINVAL);
  }
  if (state.chunks[fragment_index].empty()) {
    if (state.total_bytes + chunk.size() > max_message_bytes_) {
      pending_.erase(it);
      return Error(UV_E2BIG);
    }
    state.total_bytes += chunk.size();
    state.chunks[fragment_index] = std::move(chunk);
    ++state.received;
  } else {
    // Duplicate fragment.
    pending_.erase(it);
    return Error(UV_EINVAL);
  }
  if (state.received != state.fragment_count) return std::optional<P2pSignalingMessage>{};
  std::string inner;
  inner.reserve(state.total_bytes);
  for (const auto& piece : state.chunks) inner.append(piece);
  pending_.erase(it);
  auto decoded = DecodeP2pSignalingMessage(std::span<const std::uint8_t>(
      reinterpret_cast<const std::uint8_t*>(inner.data()), inner.size()));
  if (!decoded) return Error(decoded.error());
  if (decoded->session_id != hdr->session_id) return Error(UV_EINVAL);
  return std::optional<P2pSignalingMessage>{std::move(*decoded)};
}

}  // namespace uvpp

#endif
