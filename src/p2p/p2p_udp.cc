// uvpp - single UDP main socket for PCDN-P2P (UVNP v4.07).

#include "uvpp/p2p/p2p_udp.h"

#include "uvpp/core/clock.h"
#include "uvpp/transport/udp.h"

#include <algorithm>
#include <cstring>
#include <limits>

namespace uvpp {
namespace p2p {

#if defined(UVPP_HAS_P2P_UDP) && UVPP_HAS_P2P_UDP

namespace {

std::uint64_t EndpointHash(const Endpoint& ep) noexcept {
  std::uint64_t h = 1469598103934665603ull;
  const auto* raw = reinterpret_cast<const std::uint8_t*>(ep.raw());
  const unsigned len = ep.length();
  for (unsigned i = 0; i < len; ++i) {
    h ^= raw[i];
    h *= 1099511628211ull;
  }
  return h;
}

bool RefillBucket(double* tokens, std::uint64_t* last_ns, double rate, double burst,
                  std::uint64_t now_ns) noexcept {
  if (rate <= 0.0) return true;
  if (*last_ns == 0) {
    *last_ns = now_ns;
    *tokens = burst;
  } else if (now_ns > *last_ns) {
    const double elapsed_s = static_cast<double>(now_ns - *last_ns) / 1.0e9;
    *tokens = std::min(burst, *tokens + elapsed_s * rate);
    *last_ns = now_ns;
  }
  if (*tokens < 1.0) return false;
  *tokens -= 1.0;
  return true;
}

void EmitDrop(const UdpMainSocketOptions& options, P2pUdpDropReason reason) {
  if (!options.observer) return;
  P2pObservedEvent event;
  event.type = P2pObservedEventType::kUdpDrop;
  event.success = false;
  event.value = static_cast<std::uint32_t>(reason);
  EmitP2pEvent(options.observer, event);
}

}  // namespace

UdpMainSocket::UdpMainSocket(Loop* loop, UdpMainSocketOptions options)
    : loop_(loop), options_(std::move(options)) {}

UdpMainSocket::~UdpMainSocket() { Close(); }

Result<std::shared_ptr<UdpMainSocket>> UdpMainSocket::Create(
    Loop* loop, UdpMainSocketOptions options) {
  if (loop == nullptr) return Error(UV_EINVAL);
  if (!options.bind_address.valid()) return Error(UV_EINVAL);
  if (options.fallback_port_count > 1024) return Error(UV_EINVAL);
  if (options.max_tracked_sources == 0) return Error(UV_EINVAL);
  if ((options.global_rate_per_second > 0.0 && options.global_burst <= 0.0) ||
      (options.per_source_rate_per_second > 0.0 && options.per_source_burst <= 0.0)) {
    return Error(UV_EINVAL);
  }
  if (options.global_rate_per_second < 0.0 || options.per_source_rate_per_second < 0.0 ||
      options.global_burst < 0.0 || options.per_source_burst < 0.0) {
    return Error(UV_EINVAL);
  }
  std::shared_ptr<UdpMainSocket> socket(new UdpMainSocket(loop, std::move(options)));
  auto bound = socket->BindAndStart();
  if (!bound) return Error(bound.error());
  return socket;
}

Endpoint UdpMainSocket::WithPort(const Endpoint& base, std::uint16_t port) noexcept {
  sockaddr_storage storage{};
  const unsigned len = base.length();
  if (len == 0 || len > sizeof(storage)) return Endpoint();
  std::memcpy(&storage, base.raw(), len);
  auto* sa = reinterpret_cast<sockaddr*>(&storage);
  if (sa->sa_family == AF_INET) {
    auto* sin = reinterpret_cast<sockaddr_in*>(&storage);
    sin->sin_port = htons(port);
  } else if (sa->sa_family == AF_INET6) {
    auto* sin6 = reinterpret_cast<sockaddr_in6*>(&storage);
    sin6->sin6_port = htons(port);
  } else {
    return Endpoint();
  }
  Endpoint out;
  if (Endpoint::FromSockaddr(sa, len, &out) != 0) return Endpoint();
  return out;
}

int UdpMainSocket::BindCandidate(const Endpoint& candidate) {
  if (!candidate.valid()) return UV_EINVAL;
  return udp_->Bind(candidate, options_.bind_flags);
}

int UdpMainSocket::BindWithRotation() {
  const std::uint16_t preferred = options_.bind_address.port();
  int first_error = 0;
  if (preferred == 0) {
    const int rc = BindCandidate(options_.bind_address);
    if (rc != 0) return rc;
    stats_.port_rotations = 0;
    return 0;
  }
  int rc = BindCandidate(options_.bind_address);
  if (rc == 0) {
    stats_.port_rotations = 0;
    return 0;
  }
  first_error = rc;
  if (options_.fallback_port_count == 0) return first_error;

  std::uint32_t start = options_.fallback_port_start;
  if (start == 0) start = static_cast<std::uint32_t>(preferred) + 1;
  if (start < 1024) start = 1024;
  if (start > 65535) start = 1024;

  for (std::uint16_t i = 0; i < options_.fallback_port_count; ++i) {
    std::uint32_t candidate = start + i;
    while (candidate > 65535) candidate = 1024 + (candidate - 65536);
    if (candidate == preferred) continue;
    Endpoint ep = WithPort(options_.bind_address, static_cast<std::uint16_t>(candidate));
    if (!ep.valid()) continue;
    rc = BindCandidate(ep);
    if (rc == 0) {
      stats_.port_rotations = static_cast<std::uint32_t>(i) + 1;
      return 0;
    }
  }
  return first_error;
}

Result<void> UdpMainSocket::BindAndStart() {
  int rc = 0;
  udp_ = Udp::Create(loop_, &rc);
  if (!udp_) return Error(rc != 0 ? rc : UV_ENOMEM);
  rc = BindWithRotation();
  if (rc != 0) {
    udp_.reset();
    return Error(rc);
  }
  local_ = udp_->Local();
  if (!local_.valid()) {
    udp_.reset();
    return Error(UV_EINVAL);
  }
  global_.tokens = options_.global_burst;
  global_.last_ns = 0;
  rc = udp_->RecvStart([this](int status, const Endpoint& from, std::string_view data) {
    OnRecv(status, from, data);
  });
  if (rc != 0) {
    udp_.reset();
    local_ = Endpoint();
    return Error(rc);
  }
  if (options_.on_port_selected) options_.on_port_selected(local_.port());
  if (stats_.port_rotations > 0 && options_.observer) {
    P2pObservedEvent event;
    event.type = P2pObservedEventType::kSocketPortRotated;
    event.success = true;
    event.value = local_.port();
    EmitP2pEvent(options_.observer, event);
  }
  return Result<void>{};
}

void UdpMainSocket::SetStunSink(UvnpDatagramSink sink) { stun_sink_ = std::move(sink); }

void UdpMainSocket::SetSink(UvnpMsgType type, UvnpDatagramSink sink) {
  switch (type) {
    case UvnpMsgType::kBinder:
      binder_sink_ = std::move(sink);
      break;
    case UvnpMsgType::kProbePing:
      probe_sink_ = std::move(sink);
      break;
    case UvnpMsgType::kP2pNegotiate:
      negotiate_sink_ = std::move(sink);
      break;
    case UvnpMsgType::kKcpPayload:
      kcp_sink_ = std::move(sink);
      break;
    case UvnpMsgType::kQuicPayload:
      quic_sink_ = std::move(sink);
      break;
    default:
      if (UvnpIsSignalingMsgType(static_cast<std::uint8_t>(type))) {
        signaling_sink_ = std::move(sink);
      }
      break;
  }
}

void UdpMainSocket::SetSignalingSink(UvnpDatagramSink sink) {
  signaling_sink_ = std::move(sink);
}

int UdpMainSocket::SendRaw(const Endpoint& to, std::string_view data) {
  if (closed_ || !udp_ || !local_.valid()) return UV_EBADF;
  if (!to.valid()) return UV_EINVAL;
  if (data.size() > kUvnpMaxDatagramBytes) return UV_E2BIG;
  ++stats_.send_calls;
  const int rc = udp_->SendTo(to, data);
  if (rc < 0) ++stats_.send_failures;
  return rc;
}

int UdpMainSocket::SendPacket(const Endpoint& to, std::string_view packet) {
  return SendRaw(to, packet);
}

int UdpMainSocket::SendPrivate(const Endpoint& to, UvnpMsgType type, std::uint64_t session_id,
                               std::uint16_t flags, std::span<const std::uint8_t> body) {
  const auto raw_type = static_cast<std::uint8_t>(type);
  if (UvnpIsDataPayloadType(raw_type)) {
    // Data plane: `0xA5 | type | body`, nothing else.  |session_id| and |flags|
    // are not on the wire for these types - ownership and framing belong to the
    // inner protocol (KCP conv / QUIC CID plus its own length fields), so the
    // parameters are deliberately unused here.
    auto encoded = EncodeUvnpDataPacket(type, body);
    if (!encoded) return encoded.error();
    return SendRaw(to, *encoded);
  }
  auto encoded = EncodeUvnpPacket(type, session_id, flags, body);
  if (!encoded) return encoded.error();
  return SendRaw(to, *encoded);
}

bool UdpMainSocket::AllowGlobal(std::uint64_t now_ns) {
  if (options_.global_rate_per_second <= 0.0) return true;
  return RefillBucket(&global_.tokens, &global_.last_ns, options_.global_rate_per_second,
                      options_.global_burst, now_ns);
}

bool UdpMainSocket::AllowSource(const Endpoint& from, std::uint64_t now_ns) {
  if (options_.per_source_rate_per_second <= 0.0) return true;
  const std::uint64_t key = EndpointHash(from);
  auto it = sources_.find(key);
  if (it == sources_.end()) {
    if (sources_.size() >= options_.max_tracked_sources) {
      auto oldest = sources_.begin();
      for (auto scan = sources_.begin(); scan != sources_.end(); ++scan) {
        if (scan->second.last_seen_ns < oldest->second.last_seen_ns) oldest = scan;
      }
      sources_.erase(oldest);
    }
    SourceState state;
    state.tokens = options_.per_source_burst;
    state.last_ns = now_ns;
    state.last_seen_ns = now_ns;
    it = sources_.emplace(key, state).first;
  }
  it->second.last_seen_ns = now_ns;
  return RefillBucket(&it->second.tokens, &it->second.last_ns,
                      options_.per_source_rate_per_second, options_.per_source_burst, now_ns);
}

void UdpMainSocket::OnRecv(int status, const Endpoint& from, std::string_view data) {
  if (status != 0) {
    ++stats_.recv_errors;
    return;
  }
  ++stats_.datagrams;
  const auto bytes = std::span<const std::uint8_t>(
      reinterpret_cast<const std::uint8_t*>(data.data()), data.size());
  // Two bytes is the smallest thing that can be classified at all: the data
  // prefix plus its type.  STUN needs four, the control header twenty, and each
  // branch below applies its own floor.
  if (bytes.size() < kUvnpDataHeaderBytes) {
    ++stats_.too_short;
    EmitDrop(options_, P2pUdpDropReason::kTooShort);
    return;
  }
  const std::uint64_t now_ns = MonotonicNanos();
  if (!AllowGlobal(now_ns)) {
    ++stats_.rate_limited;
    EmitDrop(options_, P2pUdpDropReason::kRateLimited);
    return;
  }
  if (!AllowSource(from, now_ns)) {
    ++stats_.per_source_limited;
    EmitDrop(options_, P2pUdpDropReason::kPerSourceLimited);
    return;
  }

  if (UvnpIsStunMagic(bytes)) {
    if (bytes.size() < 20) {
      ++stats_.malformed;
      EmitDrop(options_, P2pUdpDropReason::kMalformed);
      return;
    }
    ++stats_.stun;
    if (stun_sink_) stun_sink_(from, bytes);
    return;
  }

  // The 20-byte control header is the only shape that needs 20 bytes up front;
  // a data datagram is valid from 3 bytes (prefix + type + one payload byte).
  if (!UvnpIsDataPrefix(bytes) && bytes.size() < kUvnpHeaderBytes) {
    ++stats_.too_short;
    EmitDrop(options_, P2pUdpDropReason::kTooShort);
    return;
  }
  if (UvnpIsDataPrefix(bytes)) {
    // Data plane: the whole outer header is `0xA5 | type`.  A datagram that
    // carries nothing behind it is malformed; there is no body length to read,
    // the datagram boundary is the length, and no session id to check - the
    // inner protocol's key (conv / CID) is the only multiplexing authority.
    if (!UvnpIsDataPayloadType(bytes[1])) {
      ++stats_.unknown_type;
      EmitDrop(options_, P2pUdpDropReason::kUnknownType);
      return;
    }
    if (bytes.size() == kUvnpDataHeaderBytes) {
      ++stats_.malformed;
      EmitDrop(options_, P2pUdpDropReason::kMalformed);
      return;
    }
    if (bytes[1] == static_cast<std::uint8_t>(UvnpMsgType::kKcpPayload)) {
      ++stats_.kcp;
      if (kcp_sink_) {
        kcp_sink_(from, bytes);
      } else {
        ++stats_.dropped_no_sink;
        EmitDrop(options_, P2pUdpDropReason::kNoSink);
      }
      return;
    }
    ++stats_.quic;
    if (quic_sink_) {
      quic_sink_(from, bytes);
    } else {
      ++stats_.dropped_no_sink;
      EmitDrop(options_, P2pUdpDropReason::kNoSink);
    }
    return;
  }
  if (std::memcmp(bytes.data(), "UVNP", 4) != 0) {
    ++stats_.unknown_magic;
    EmitDrop(options_, P2pUdpDropReason::kUnknownMagic);
    return;
  }
  auto header = ParseUvnpHeader(bytes);
  if (!header) {
    if (header.error() == UV_ENOTSUP) {
      ++stats_.unsupported;
      EmitDrop(options_, P2pUdpDropReason::kUnsupported);
    } else {
      ++stats_.malformed;
      EmitDrop(options_, P2pUdpDropReason::kMalformed);
    }
    return;
  }
  if (header->version == kUvnpVersionLegacy) {
    ++stats_.negotiate;
    if (negotiate_sink_) {
      negotiate_sink_(from, bytes);
    } else {
      ++stats_.dropped_no_sink;
      EmitDrop(options_, P2pUdpDropReason::kNoSink);
    }
    return;
  }
  DispatchVersion2(from, bytes, *header, now_ns);
}

void UdpMainSocket::DispatchVersion2(const Endpoint& from,
                                     std::span<const std::uint8_t> packet,
                                     const UvnpHeader& header, std::uint64_t now_ns) {
  (void)now_ns;
  const auto type = header.type;
  if (!UvnpIsKnownMsgType(type)) {
    ++stats_.unknown_type;
    EmitDrop(options_, P2pUdpDropReason::kUnknownType);
    return;
  }
  switch (static_cast<UvnpMsgType>(type)) {
    case UvnpMsgType::kBinder:
      if (packet.size() < kUvnpMinBinderBytes || packet.size() > kUvnpMaxBinderBytes ||
          header.body_len != kUvnpBinderBodyBytes) {
        ++stats_.malformed;
        EmitDrop(options_, P2pUdpDropReason::kMalformed);
        return;
      }
      ++stats_.binder;
      if (binder_sink_) {
        binder_sink_(from, packet);
      } else {
        ++stats_.dropped_no_sink;
      }
      return;
    case UvnpMsgType::kProbePing:
      if (packet.size() > kUvnpMaxProbeBytes ||
          header.body_len < kUvnpProbeFixedBytes) {
        ++stats_.malformed;
        EmitDrop(options_, P2pUdpDropReason::kMalformed);
        return;
      }
      ++stats_.probe;
      if (probe_sink_) {
        probe_sink_(from, packet);
      } else {
        ++stats_.dropped_no_sink;
      }
      return;
    case UvnpMsgType::kP2pNegotiate:
      if (packet.size() > kUvnpMaxNegotiateBytes) {
        ++stats_.malformed;
        EmitDrop(options_, P2pUdpDropReason::kMalformed);
        return;
      }
      if ((header.flags & kUvnpFlagProtobuf) == 0) {
        ++stats_.unsupported;
        EmitDrop(options_, P2pUdpDropReason::kUnsupported);
        return;
      }
      ++stats_.negotiate;
      if (negotiate_sink_) {
        negotiate_sink_(from, packet);
      } else {
        ++stats_.dropped_no_sink;
      }
      return;
    case UvnpMsgType::kKcpPayload:
      ++stats_.kcp;
      if (kcp_sink_) {
        kcp_sink_(from, packet);
      } else {
        ++stats_.dropped_no_sink;
      }
      return;
    case UvnpMsgType::kQuicPayload:
      ++stats_.quic;
      if (quic_sink_) {
        quic_sink_(from, packet);
      } else {
        ++stats_.dropped_no_sink;
      }
      return;
    case UvnpMsgType::kSignalingFirst:
    case UvnpMsgType::kSignalingLast:
      break;
    default:
      break;
  }
  if (!UvnpIsSignalingMsgType(type)) {
    ++stats_.unknown_type;
    EmitDrop(options_, P2pUdpDropReason::kUnknownType);
    return;
  }
  if (header.body_len > kUvnpMaxSignalingBytes - kUvnpHeaderBytes ||
      (header.flags & kUvnpFlagProtobuf) == 0) {
    ++stats_.unsupported;
    EmitDrop(options_, P2pUdpDropReason::kUnsupported);
    return;
  }
  ++stats_.signaling;
  if (signaling_sink_) {
    signaling_sink_(from, packet);
  } else {
    ++stats_.dropped_no_sink;
    EmitDrop(options_, P2pUdpDropReason::kNoSink);
  }
}

void UdpMainSocket::Close() {
  if (closed_) return;
  closed_ = true;
  if (udp_) {
    udp_->RecvStop();
    udp_.reset();
  }
  local_ = Endpoint();
  stun_sink_ = {};
  binder_sink_ = {};
  probe_sink_ = {};
  negotiate_sink_ = {};
  kcp_sink_ = {};
  quic_sink_ = {};
  signaling_sink_ = {};
}

#endif  // UVPP_HAS_P2P_UDP

}  // namespace p2p
}  // namespace uvpp