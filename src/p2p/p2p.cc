// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/p2p/p2p.h>

#include <uvpp/core/hash.h>
#include <uvpp/resilience/rate_limit.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <map>
#include <optional>
#include <utility>
#include <vector>

#include <uvpp/core/clock.h>
#include <uvpp/core/go.h>
#include <uvpp/platform/random.h>
#include <uvpp/core/task.h>

namespace uvpp {
namespace p2p {
namespace {

constexpr std::uint16_t kPmpPort = 5351;
constexpr std::size_t kInboxDepth = 32;
/// Every KCP v2 frame is a 29 byte header at minimum; anything shorter cannot be one.
constexpr std::size_t kKcpMinDatagram = 29;

std::uint64_t LoadLe64(const std::uint8_t* p) {
  std::uint64_t v = 0;
  for (int i = 0; i < 8; ++i) v |= static_cast<std::uint64_t>(p[i]) << (i * 8);
  return v;
}

std::uint32_t LoadBe32(const std::uint8_t* p) {
  return (static_cast<std::uint32_t>(p[0]) << 24) | (static_cast<std::uint32_t>(p[1]) << 16) |
         (static_cast<std::uint32_t>(p[2]) << 8) | static_cast<std::uint32_t>(p[3]);
}

stun::TransactionId NewTransaction() {
  stun::TransactionId id{};
  // Blocking on purpose: this runs on the loop thread and asks the OS for 96 bits
  // (`getrandom` / `BCryptGenRandom` / `SecRandomCopyBytes`), not I/O.
  if (const int rc = RandomBytes(id.data(), id.size()); rc < 0) {
    // A weak transaction id breaks correlation, not the process: fall back to the clock
    // so the probe still works, just not unguessably so.
    const std::uint64_t stamp = static_cast<std::uint64_t>(MonotonicNanos());
    std::memcpy(id.data(), &stamp, sizeof(stamp));
  }
  return id;
}

struct Inbox {
  Endpoint from;
  std::string payload;
};

/// A STUN binding request that |request| was answered from a changed source.
struct StunReply {
  Endpoint from;
  stun::Message message;
};

bool SameIpAddress(const Endpoint& lhs, const Endpoint& rhs) {
  if (!lhs.valid() || !rhs.valid() || lhs.family() != rhs.family()) {
    return false;
  }
  if (lhs.family() == AF_INET) {
    const auto* a = reinterpret_cast<const sockaddr_in*>(lhs.raw());
    const auto* b = reinterpret_cast<const sockaddr_in*>(rhs.raw());
    return std::memcmp(&a->sin_addr, &b->sin_addr, sizeof(a->sin_addr)) == 0;
  }
  if (lhs.family() == AF_INET6) {
    const auto* a = reinterpret_cast<const sockaddr_in6*>(lhs.raw());
    const auto* b = reinterpret_cast<const sockaddr_in6*>(rhs.raw());
    return std::memcmp(&a->sin6_addr, &b->sin6_addr, sizeof(a->sin6_addr)) == 0;
  }
  return false;
}

bool IsUnspecifiedAddress(const Endpoint& endpoint) {
  if (!endpoint.valid()) {
    return true;
  }
  if (endpoint.family() == AF_INET) {
    return reinterpret_cast<const sockaddr_in*>(endpoint.raw())->sin_addr.s_addr == 0;
  }
  if (endpoint.family() == AF_INET6) {
    static const std::uint8_t kAny[16] = {};
    return std::memcmp(&reinterpret_cast<const sockaddr_in6*>(endpoint.raw())->sin6_addr, kAny,
                       16) == 0;
  }
  return false;
}

/// Compare the socket's bound endpoint with the STUN observed mapping.  A socket
/// bound to 0.0.0.0/:: reports a wildcard locally, so fall back to checking that
/// the observed address belongs to a local interface (and the port matches).
bool EndpointMatchesLocal(const Endpoint& local, const Endpoint& mapped) {
  if (!local.valid() || !mapped.valid() || local.family() != mapped.family() ||
      local.port() != mapped.port()) {
    return false;
  }
  if (IsUnspecifiedAddress(local)) {
    return IsLocalInterfaceAddress(mapped);
  }
  return local == mapped;
}

}  // namespace

struct Socket::Impl {
  Loop* loop = nullptr;
  Options options;
  std::shared_ptr<Udp> socket;
  Endpoint local;
  /// The one queue both waiters share. STUN and NAT-PMP probes are serialised by their
  /// callers (there is never a STUN probe and a NAT-PMP query in flight at once on the
  /// same socket), so one queue is enough and the filtering stays trivial: a waiter
  /// drops what is not its answer. Dropping is safe because the alternative - putting it
  /// back - would let a flood of foreign packets starve the real answer.
  std::shared_ptr<Channel<Inbox>> inbox;
  std::map<std::uint64_t, std::weak_ptr<KcpStream>> sessions;
  std::shared_ptr<Channel<std::shared_ptr<KcpStream>>> accept;
  bool server_mode = false;
  KcpOptions server_config;
  Endpoint gateway;
  bool gateway_resolved = false;
  Stats stats;
  std::optional<TokenBucket> unknown_bucket;

  bool AllowUnclassified() {
    if (!unknown_bucket.has_value()) {
      return true;
    }
    if (unknown_bucket->TryTake(1.0)) {
      return true;
    }
    ++stats.unknown_rate_limited;
    return false;
  }

  void Dispatch(const Endpoint& from, std::string_view data);
  Result<Endpoint> ResolveGateway();
  void Forget(std::uint64_t conv) { sessions.erase(conv); }

  Task<Result<StunReply>> StunExchange(const Endpoint& to, const stun::Message& request,
                                       std::chrono::milliseconds timeout, int attempts,
                                       CancelToken token);
  Task<Result<Endpoint>> StunBindAt(const Endpoint& to, std::chrono::milliseconds timeout,
                                    int attempts, CancelToken token);
  Task<Result<NatProbeResult>> NatProbe(const Endpoint& to, bool change_ip, bool change_port,
                                          std::chrono::milliseconds timeout, int attempts,
                                          CancelToken token);
  Task<Result<Inbox>> NatQuery(std::string_view request, std::uint8_t request_opcode,
                               std::chrono::milliseconds timeout, int attempts,
                               CancelToken token);
  Task<Result<Endpoint>> LocalIpv4Toward(const Endpoint& destination);
  /// Local source address the main socket would use toward |destination|, for either
  /// family. Port is 0: PCP echoes an address, not a port.
  Task<Result<Endpoint>> LocalAddressToward(const Endpoint& destination);
  /// 借路由表挑本机 IPv6 源地址（`connect()` 一个 IPv6 目标后读 `getsockname()`，不发包），
  /// 只接受 `kGlobalUnicast` / `kUniqueLocal`。
  Task<Result<Endpoint>> ProbeLocalIpv6(const Endpoint& target, CancelToken token);
  /// PCP MAP from the main socket. |filters| (PCP FILTER options) is copied into the
  /// request and dropped when |lifetime_seconds| == 0 (a delete MAP must not carry FILTER).
  Task<Result<nat::Mapping>> PcpMapPort(nat::Protocol transport,
                                        std::uint16_t suggested_external_port,
                                        std::uint32_t lifetime_seconds,
                                        std::vector<nat::PcpFilter> filters,
                                        std::chrono::milliseconds timeout, int attempts,
                                        CancelToken token);
  std::shared_ptr<nat::PortMapper> port_mapper;
#if defined(UVPP_HAS_P2P_NEGOTIATION) && UVPP_HAS_P2P_NEGOTIATION
  std::optional<P2pCandidate> mapping_candidate;
#endif
  std::function<void(const nat::MappingLostEvent&)> mapping_lost_callback;
};

void Socket::Impl::Dispatch(const Endpoint& from, std::string_view data) {
  ++stats.datagrams;
  const auto* bytes = reinterpret_cast<const std::uint8_t*>(data.data());

  // 1. STUN: the magic cookie sits at a fixed offset and is 32 bits of 0x2112A442.
  //    Checking it first is deliberate - a STUN answer can come from any source
  //    (that is exactly what a filtering probe measures), so it must not be gated
  //    on "who sent this".
  if (data.size() >= 20 && LoadBe32(bytes + 4) == stun::kMagicCookie) {
    ++stats.stun;
    Inbox box{from, std::string(data)};
    (void)inbox->TrySend(std::move(box));
    return;
  }
  // 2. NAT-PMP: version 0, from our gateway. A NAT-PMP request is 2 or 12 bytes and a
  //    reply 8/12/16, all under the KCP minimum, so there is no room for confusion.
  if (gateway_resolved && from == gateway && data.size() >= 8 && bytes[0] == 0) {
    ++stats.nat;
    Inbox box{from, std::string(data)};
    (void)inbox->TrySend(std::move(box));
    return;
  }
  // 2b. PCP: version 2 response (R=1) with ANNOUNCE/MAP/PEER opcode, from our
  //     gateway.  PCP and NAT-PMP share UDP 5351, distinguished by the first
  //     byte (2 vs 0).
  if (gateway_resolved && from == gateway && data.size() >= 24 && bytes[0] == 2 &&
      (bytes[1] & 0x80) != 0 && (bytes[1] & 0x7F) <= 3) {
    ++stats.nat;
    Inbox box{from, std::string(data)};
    (void)inbox->TrySend(std::move(box));
    return;
  }
#if defined(UVPP_HAS_KCP) && UVPP_HAS_KCP
  // 3. KCP: 64-bit conv in the first eight bytes, little endian (v2 wire order).
  if (data.size() < 8) {
    ++stats.unknown;
    (void)AllowUnclassified();
    return;
  }
  const std::uint64_t conv = LoadLe64(bytes);
  auto found = sessions.find(conv);
  if (found != sessions.end()) {
    if (auto session = found->second.lock()) {
      ++stats.kcp;
      (void)session->Feed(std::span<const std::uint8_t>(bytes, data.size()), from);
      return;
    }
    sessions.erase(found);  // dead entry, keep the table honest
  }
  if (!server_mode || data.size() < kKcpMinDatagram || sessions.size() >= options.max_sessions) {
    if (!AllowUnclassified()) {
      ++stats.unknown;
      return;
    }
    ++stats.kcp_rejected;
    return;
  }
  auto session = KcpStream::Adopt(socket, from, server_config, conv);
  if (!session) {
    if (!AllowUnclassified()) {
      ++stats.unknown;
      return;
    }
    ++stats.kcp_rejected;
    return;
  }
  sessions.emplace(conv, std::weak_ptr<KcpStream>(session));
  ++stats.kcp_sessions;
  ++stats.kcp;
  (void)session->Feed(std::span<const std::uint8_t>(bytes, data.size()), from);
  (void)accept->TrySend(session);
#else
  // Trim build (`-DUVPP_KCP=OFF`): no KCP session table exists, so a KCP-shaped
  // datagram is just another unclassified packet.
  ++stats.unknown;
  (void)AllowUnclassified();
#endif
}

Result<Endpoint> Socket::Impl::ResolveGateway() {
  if (!gateway_resolved) {
    gateway_resolved = true;
    if (options.gateway.valid()) {
      gateway = options.gateway;  // explicit: no route lookup, no guessing
      return gateway;
    }
    // `FindDefaultGatewayIpv4` is a top level function (`uvpp::`, not `uvpp::nat::`),
    // and it returns the next hop with whatever port the OS table carries - which for a
    // route is 0. NAT-PMP lives on 5351, so the port is replaced, keeping the address.
    if (auto found = FindDefaultGatewayIpv4(); found) {
      const Endpoint hop = (*found).gateway;
      if (hop.valid()) {
        // Rebuild with the fixed port: `ToString()` already renders "ip:port", so take
        // its address text and re-parse against the NAT-PMP port.
        std::string text = hop.ToString();
        const auto colon = text.rfind(':');
        if (colon != std::string::npos) {
          text.resize(colon);
        }
        if (text.find(':') != std::string::npos) {
          text = "[" + text + "]";  // IPv6 literal
        }
        gateway = Endpoint::FromString(text.c_str(), kPmpPort);
      }
    }
  }
  if (!gateway.valid()) {
    return Error(UV_ENOTSUP);  // no IPv4 default route, or IPv6 only: nothing to ask
  }
  return gateway;
}

Task<Result<StunReply>> Socket::Impl::StunExchange(const Endpoint& to, const stun::Message& request,
                                                   std::chrono::milliseconds timeout, int attempts,
                                                   CancelToken token) {
  if (!to.valid()) {
    co_return Error(UV_EINVAL);
  }
  const std::string wire = request.Encode();
  Result<StunReply> last = Error(UV_ETIMEDOUT);
  for (int attempt = 0; attempt < attempts; ++attempt) {
    if (token.cancelled()) {
      co_return Error(UV_ECANCELED);
    }
    if (const int sent = socket->TrySend(to, wire); sent < 0) {
      co_return Error(sent);
    }
    Deadline deadline(loop, timeout, token);
    for (;;) {
      Result<Inbox> datagram = co_await inbox->Recv(deadline.Token());
      if (!datagram) {
        last = Error(token.cancelled() ? UV_ECANCELED : UV_ETIMEDOUT);
        break;
      }
      Result<stun::Message> decoded = stun::Message::Decode((*datagram).payload);
      if (!decoded) {
        continue;
      }
      // The transaction id is the correlation, not the source: a filtering probe
      // expects its answer from somewhere else.
      if ((*decoded).transaction() != request.transaction()) {
        continue;
      }
      if ((*decoded).type() == stun::MessageType::kBindingRequest) {
        continue;
      }
      co_return StunReply{(*datagram).from, std::move(*decoded)};
    }
    if (last.error() == UV_ECANCELED) {
      co_return last;
    }
  }
  co_return last;
}

Task<Result<Endpoint>> Socket::Impl::StunBindAt(const Endpoint& to, std::chrono::milliseconds timeout,
                                                int attempts, CancelToken token) {
  stun::Message request(stun::MessageType::kBindingRequest, NewTransaction());
  request.SetSoftware("uvpp-p2p");
  UVPP_TRY(reply, co_await StunExchange(to, request, timeout, attempts, token));
  if ((*reply).message.type() == stun::MessageType::kBindingError) {
    co_return Error(UV_EPROTO);
  }
  if (auto mapped = (*reply).message.xor_mapped_address(); mapped) {
    co_return *mapped;
  }
  if (auto mapped = (*reply).message.mapped_address(); mapped) {
    co_return *mapped;
  }
  co_return Error(UV_EPROTO);
}

Task<Result<NatProbeResult>> Socket::Impl::NatProbe(const Endpoint& to, bool change_ip,
                                                         bool change_port,
                                                         std::chrono::milliseconds timeout,
                                                         int attempts, CancelToken token) {
  if (!to.valid()) {
    co_return Error(UV_EINVAL);
  }
  stun::Message request(stun::MessageType::kBindingRequest, NewTransaction());
  request.SetSoftware("uvpp-p2p-nat");
  if (change_ip || change_port) {
    request.SetChangeRequest(change_ip, change_port);
  }
  const std::uint64_t started = MonotonicNanos();
  UVPP_TRY(reply, co_await StunExchange(to, request, timeout, attempts, token));
  const std::uint64_t elapsed = MonotonicNanos() - started;
  NatProbeResult outcome;
  outcome.from = (*reply).from;
  outcome.rtt_ms = static_cast<std::uint32_t>(
      std::min<std::uint64_t>(elapsed / 1'000'000ULL, 0xFFFFFFFFULL));
  if ((*reply).message.type() != stun::MessageType::kBindingSuccess) {
    co_return Error(UV_EPROTO);
  }
  // RESPONSE-ORIGIN must agree with the datagram's actual source; a mismatch is a
  // probe inconsistency, never a usable measurement.
  if (auto origin = (*reply).message.response_origin(); origin && *origin != (*reply).from) {
    outcome.answered = false;
    outcome.response_origin_ok = false;
    co_return outcome;
  }
  if (auto mapped = (*reply).message.xor_mapped_address(); mapped) {
    outcome.mapped = *mapped;
  } else if (auto mapped = (*reply).message.mapped_address(); mapped) {
    outcome.mapped = *mapped;
  } else {
    co_return Error(UV_EPROTO);
  }
  outcome.answered = true;
  co_return outcome;
}

Task<Result<Inbox>> Socket::Impl::NatQuery(std::string_view request, std::uint8_t request_opcode,
                                           std::chrono::milliseconds timeout, int attempts,
                                           CancelToken token) {
  UVPP_TRY(target, ResolveGateway());
  const Endpoint to = *target;
  Result<Inbox> last = Error(UV_ETIMEDOUT);
  auto window = timeout;
  for (int attempt = 0; attempt < attempts; ++attempt) {
    if (token.cancelled()) {
      co_return Error(UV_ECANCELED);
    }
    if (const int sent = socket->TrySend(to, request); sent < 0) {
      co_return Error(sent);
    }
    Deadline deadline(loop, window, token);
    for (;;) {
      Result<Inbox> datagram = co_await inbox->Recv(deadline.Token());
      if (!datagram) {
        last = Error(token.cancelled() ? UV_ECANCELED : UV_ETIMEDOUT);
        break;
      }
      if ((*datagram).from != to) {
        continue;  // not the gateway
      }
      if (!nat::IsPmpReply((*datagram).payload, request_opcode)) {
        continue;  // answer to a different opcode (a mapping reply while we ask for the address)
      }
      co_return std::move(*datagram);
    }
    if (last.error() == UV_ECANCELED) {
      co_return last;
    }
    // NAT-PMP §3.1: retransmit with exponential backoff (250 ms, 500 ms, 1 s, ...).
    window = std::min<std::chrono::milliseconds>(window * 2, std::chrono::seconds(2));
  }
  co_return last;
}

Task<Result<Endpoint>> Socket::Impl::LocalIpv4Toward(const Endpoint& destination) {
  if (options.bind.valid() && options.bind.family() == AF_INET) {
    std::string host = options.bind.ToString();
    const std::size_t colon = host.rfind(':');
    if (colon != std::string::npos) {
      host.resize(colon);
    }
    if (host != "0.0.0.0") {
      Endpoint out;
      if (Endpoint::ParseIpv4(host.c_str(), 0, &out) == 0) {
        co_return out;
      }
    }
  }
  Endpoint target = destination;
  if (!target.valid()) {
    UVPP_TRY(resolved, ResolveGateway());
    target = *resolved;
  }
  if (!target.valid() || target.family() != AF_INET) {
    co_return Error(UV_EADDRNOTAVAIL);
  }
  int create_error = 0;
  auto probe = Udp::Create(loop, &create_error);
  if (!probe) {
    co_return Error(create_error);
  }
  if (const int rc = probe->Connect(target); rc < 0) {
    co_return Error(rc);
  }
  const Endpoint local = probe->Local();
  if (!local.valid() || local.family() != AF_INET) {
    co_return Error(UV_EADDRNOTAVAIL);
  }
  std::string host = local.ToString();
  const std::size_t colon = host.rfind(':');
  if (colon != std::string::npos) {
    host.resize(colon);
  }
  Endpoint out;
  if (Endpoint::ParseIpv4(host.c_str(), 0, &out) != 0) {
    co_return Error(UV_EADDRNOTAVAIL);
  }
  co_return out;
}

Task<Result<Endpoint>> Socket::Impl::LocalAddressToward(const Endpoint& destination) {
  if (destination.valid() && destination.family() == AF_INET) {
    co_return co_await LocalIpv4Toward(destination);
  }
  // IPv6: no `ParseIpv6` helper exists, so let the kernel pick the source by asking a
  // throwaway connected socket - same trick `LocalIpv4Toward` uses for IPv4.
  Endpoint target = destination;
  if (!target.valid()) {
    UVPP_TRY(resolved, ResolveGateway());
    target = *resolved;
  }
  if (!target.valid()) {
    co_return Error(UV_EADDRNOTAVAIL);
  }
  int create_error = 0;
  auto probe = Udp::Create(loop, &create_error);
  if (!probe) {
    co_return Error(create_error);
  }
  if (const int rc = probe->Connect(target); rc < 0) {
    co_return Error(rc);
  }
  const Endpoint bound = probe->Local();
  if (!bound.valid() || bound.family() != target.family()) {
    co_return Error(UV_EADDRNOTAVAIL);
  }
  co_return bound;
}

Task<Result<Endpoint>> Socket::Impl::ProbeLocalIpv6(const Endpoint& target, CancelToken token) {
  if (token.cancelled()) {
    co_return Error(UV_ECANCELED);
  }
  Endpoint probe_target = target;
  if (!probe_target.valid()) {
    // 默认探测点：Google DNS 的 IPv6 地址。只借路由表，一个包都不发。
    probe_target = Endpoint::FromString("2001:4860:4860::8888", 53);
  }
  if (!probe_target.valid() || probe_target.family() != AF_INET6) {
    co_return Error(UV_EAFNOSUPPORT);
  }
  auto local = co_await LocalAddressToward(probe_target);
  if (!local) {
    co_return Error(local.error());
  }
  if (local->family() != AF_INET6) {
    co_return Error(UV_EADDRNOTAVAIL);
  }
  const Ipv6AddressClass cls = ClassifyIpv6Address(*local);
  if (cls != Ipv6AddressClass::kGlobalUnicast && cls != Ipv6AddressClass::kUniqueLocal) {
    // 链路本地（要 scope id，发到对端没用）/ 回环 / 文档前缀等，都不算"可开针孔的地址"。
    co_return Error(UV_EADDRNOTAVAIL);
  }
  if (token.cancelled()) {
    co_return Error(UV_ECANCELED);
  }
  co_return *local;
}

Task<Result<nat::Mapping>> Socket::Impl::PcpMapPort(nat::Protocol transport,
                                                     std::uint16_t suggested_external_port,
                                                     std::uint32_t lifetime_seconds,
                                                     std::vector<nat::PcpFilter> filters,
                                                     std::chrono::milliseconds timeout,
                                                     int attempts, CancelToken token) {
  if (local.port() == 0) {
    co_return Error(UV_EINVAL);
  }
  UVPP_TRY(gateway_endpoint, ResolveGateway());
  const Endpoint target = *gateway_endpoint;
  if (!target.valid() || (target.family() != AF_INET && target.family() != AF_INET6)) {
    co_return Error(UV_ENOTSUP);
  }
  UVPP_TRY(local_client, co_await LocalAddressToward(target));
  std::string nonce(12, '\0');
  std::uint64_t first = 0;
  std::uint64_t second = 0;
  if (RandomUInt64(&first) != 0 || RandomUInt64(&second) != 0) {
    co_return Error(UV_EIO);
  }
  for (std::size_t i = 0; i < 8; ++i) {
    nonce[i] = static_cast<char>((first >> (8 * i)) & 0xFF);
  }
  for (std::size_t i = 0; i < 4; ++i) {
    nonce[8 + i] = static_cast<char>((second >> (8 * i)) & 0xFF);
  }
  nat::MappingRequest request;
  request.protocol = transport;
  request.internal_port = local.port();
  request.suggested_external_port = suggested_external_port;
  request.lifetime_seconds = lifetime_seconds;
  if (lifetime_seconds != 0) {
    request.filters = std::move(filters);  // a delete MAP must not carry FILTER
  }
  const std::string wire = nat::PcpEncodeMap(request, nonce, *local_client);
  if (wire.empty()) {
    co_return Error(UV_EINVAL);
  }
  const std::string_view nonce_view = nonce;
  Result<nat::PcpMapReply> last = Error(UV_ETIMEDOUT);
  auto window = timeout;
  for (int attempt = 0; attempt < attempts; ++attempt) {
    if (token.cancelled()) {
      co_return Error(UV_ECANCELED);
    }
    if (const int sent = socket->TrySend(target, wire); sent < 0) {
      co_return Error(sent);
    }
    Deadline deadline(loop, window, token);
    for (;;) {
      Result<Inbox> datagram = co_await inbox->Recv(deadline.Token());
      if (!datagram) {
        last = Error(token.cancelled() ? UV_ECANCELED : UV_ETIMEDOUT);
        break;
      }
      if ((*datagram).from != target) {
        continue;
      }
      auto decoded = nat::PcpDecodeMap(nonce_view, *local_client, (*datagram).payload);
      if (!decoded.has_value()) {
        continue;
      }
      const int error = nat::PcpResultError((*decoded).result);
      if (error != 0) {
        co_return Error(error);
      }
      if ((*decoded).internal_port != local.port()) {
        continue;
      }
      nat::Mapping mapping;
      mapping.protocol = transport;
      mapping.external_address = (*decoded).external_address;
      mapping.internal_port = local.port();
      mapping.external_port = (*decoded).external_port;
      mapping.lifetime_seconds = (*decoded).lifetime;
      co_return mapping;
    }
    if (last.error() == UV_ECANCELED) {
      co_return Error(last.error());
    }
    window = std::min<std::chrono::milliseconds>(window * 2, std::chrono::seconds(2));
  }
  co_return Error(last.error());
}

Socket::Socket(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

Socket::~Socket() {
  if (impl_ && impl_->socket) {
    // Stop the receive pump before the socket dies: the callback captures this object.
    impl_->socket->RecvStop();
  }
}

Result<std::shared_ptr<Socket>> Socket::Create(Loop* loop, Options options) {
  if (loop == nullptr) {
    return Error(UV_EINVAL);
  }
  if (!options.bind.valid()) {
    return Error(UV_EINVAL);
  }
  auto impl = std::make_unique<Impl>();
  impl->loop = loop;
  impl->options = std::move(options);
  // Not a coroutine, so no UVPP_TRY here, and `Udp::Create` reports failure through an
  // out parameter (it is a factory, not a fallible wrapper).
  int create_error = 0;
  std::shared_ptr<Udp> socket = Udp::Create(loop, &create_error);
  if (!socket) {
    return Error(create_error);
  }
  const int bound = socket->Bind(impl->options.bind, 0);
  if (bound < 0) {
    return Error(bound);
  }
  if (!impl->options.socket.empty()) {
    if (const int rc = socket->SetOptions(impl->options.socket); rc < 0) {
      return Error(rc);
    }
  }
  impl->socket = std::move(socket);
  impl->local = impl->socket->Local();
  if (!impl->local.valid()) {
    return Error(UV_EADDRNOTAVAIL);
  }
  impl->inbox = std::make_shared<Channel<Inbox>>(kInboxDepth);
  impl->accept = std::make_shared<Channel<std::shared_ptr<KcpStream>>>(std::max<std::size_t>(1, impl->options.backlog));
  if (impl->options.unknown_rate_per_second > 0.0) {
    const double burst = impl->options.unknown_burst > 0.0
                             ? impl->options.unknown_burst
                             : std::max(impl->options.unknown_rate_per_second * 0.01, 1.0);
    impl->unknown_bucket.emplace(impl->options.unknown_rate_per_second, burst);
  }
  auto self = std::shared_ptr<Socket>(new Socket(std::move(impl)));

  // The single `RecvStart` for the whole port. Everything downstream - KCP, STUN,
  // NAT-PMP - is demultiplexed here, because a second `RecvStart` on the same
  // `uv_udp_t` would be refused with `UV_EALREADY`.
  Impl* raw = self->impl_.get();
  const int started = self->impl_->socket->RecvStart(
      [raw](int status, const Endpoint& from, std::string_view data) mutable {
        if (status != 0) {
          // `UV_EMSGSIZE` means the datagram was truncated: feeding half a KCP packet
          // would desync the peer's send window, so a short read is dropped and counted.
          ++raw->stats.unknown;
          return;
        }
        raw->Dispatch(from, data);
      });
  if (started < 0) {
    return Error(started);
  }
  return self;
}

Endpoint Socket::local_endpoint() const { return impl_->local; }

std::uint16_t Socket::port() const noexcept { return impl_->local.port(); }

Loop* Socket::loop() const noexcept { return impl_->loop; }

Stats Socket::stats() const { return impl_->stats; }

std::size_t Socket::session_count() const {
  std::size_t live = 0;
  for (const auto& [conv, weak] : impl_->sessions) {
    (void)conv;
    if (!weak.expired()) {
      ++live;
    }
  }
  return live;
}

Task<Result<std::shared_ptr<KcpStream>>> Socket::DialKcp(Endpoint peer, KcpOptions config,
                                                        CancelToken token) {
  if (!peer.valid()) {
    co_return Error(UV_EINVAL);
  }
  if (token.cancelled()) {
    co_return Error(UV_ECANCELED);
  }
  if (impl_->sessions.size() >= impl_->options.max_sessions) {
    co_return Error(UV_EMFILE);
  }
  // Pick a conv nobody on this port uses. A collision would silently cross the streams,
  // so it is checked against the live table (and against dead-but-present entries, which
  // `Feed` would resurrect).
  std::uint64_t conv = 0;
  for (int attempt = 0; attempt < 16; ++attempt) {
    std::uint64_t drawn = 0;
    if (const int rc = RandomUInt64(&drawn); rc < 0) {
      co_return Error(rc);
    }
    conv = drawn;
    if (conv == 0) {
      continue;
    }
    if (impl_->sessions.find(conv) == impl_->sessions.end()) {
      break;
    }
    conv = 0;
  }
  if (conv == 0) {
    co_return Error(UV_EAGAIN);
  }
#if defined(UVPP_HAS_KCP) && UVPP_HAS_KCP
  std::shared_ptr<KcpStream> session = KcpStream::Adopt(impl_->socket, peer, config, conv);
  if (!session) {
    co_return Error(UV_ENOMEM);
  }
  impl_->sessions.emplace(conv, std::weak_ptr<KcpStream>(session));
  ++impl_->stats.kcp_sessions;
  co_return session;
#else
  // Trim build (`-DUVPP_KCP=OFF`): keep the signature, fail closed.
  (void)config;
  (void)conv;
  co_return Error(UV_ENOTSUP);
#endif
}

void Socket::SetKcpServer(KcpOptions config, std::size_t backlog) {
#if defined(UVPP_HAS_KCP) && UVPP_HAS_KCP
  impl_->server_mode = true;
  impl_->server_config = std::move(config);
  if (backlog != 0 && backlog != impl_->options.backlog) {
    impl_->options.backlog = backlog;
    auto fresh = std::make_shared<Channel<std::shared_ptr<KcpStream>>>(std::max<std::size_t>(1, backlog));
    // Keep queued sessions: drain and re-queue, so a `SetKcpServer` after traffic
    // arrived does not silently drop accepted sessions.
    for (;;) {
      auto queued = impl_->accept->TryRecv();
      if (!queued) {
        break;
      }
      (void)fresh->TrySend(std::move(*queued));
    }
    impl_->accept = std::move(fresh);
  }
#else
  // Trim build (`-DUVPP_KCP=OFF`): nothing can be accepted, so do not pretend.
  (void)config;
  (void)backlog;
#endif
}


Task<Result<std::shared_ptr<KcpStream>>> Socket::AcceptKcp(CancelToken token) {
  if (token.cancelled()) {
    co_return Error(UV_ECANCELED);
  }
  if (!impl_->server_mode) {
    // Nothing can ever arrive: fail fast instead of waiting for a cancel that may never
    // come. `SetKcpServer` is the fix, so say what is missing.
    co_return Error(UV_EINVAL);
  }
#if defined(UVPP_HAS_KCP) && UVPP_HAS_KCP
  UVPP_TRY(session, co_await impl_->accept->Recv(token));
  if (!*session) {
    co_return Error(UV_EOF);
  }
  co_return *session;
#else
  // Trim build (`-DUVPP_KCP=OFF`): `SetKcpServer` never enables server mode.
  co_return Error(UV_ENOTSUP);
#endif
}

Task<Result<Endpoint>> Socket::ExternalAddress(std::chrono::milliseconds timeout, CancelToken token) {
  const std::string wire = nat::PmpEncodeAddressQuery();
  UVPP_TRY(reply, co_await impl_->NatQuery(wire, 0, timeout, 4, token));
  co_return nat::DecodePmpAddressReply((*reply).payload);
}

Task<Result<nat::Mapping>> Socket::MapPort(nat::Protocol transport, std::uint16_t suggested_external_port,
                                          std::uint32_t lifetime_seconds, CancelToken token) {
  if (port() == 0) {
    co_return Error(UV_EINVAL);
  }
  nat::MappingRequest request;
  request.protocol = transport;
  request.internal_port = port();
  request.suggested_external_port = suggested_external_port;
  request.lifetime_seconds = lifetime_seconds;
  const std::string wire = nat::PmpEncodeMap(request);
  const auto opcode = static_cast<std::uint8_t>(nat::PmpReplyOpcode(transport) & 0x7F);
  UVPP_TRY(reply, co_await impl_->NatQuery(wire, opcode, std::chrono::milliseconds(250), 9, token));
  UVPP_TRY(mapping, nat::DecodePmpMapReply((*reply).payload, transport, port()));
  if ((*mapping).active()) {
    // NAT-PMP's mapping reply carries no address (RFC 6886 §3.3), so ask separately.
    // Failing here is not an error: the port and lifetime are what the caller needs.
    if (auto address = co_await ExternalAddress(std::chrono::milliseconds(250), token); address) {
      (*mapping).external_address = *address;
    }
  }
  co_return *mapping;
}

Task<Result<nat::Mapping>> Socket::UnmapPort(nat::Protocol transport, CancelToken token) {
  co_return co_await MapPort(transport, 0, 0, token);
}

namespace {

/// 端点里的地址部分（IPv6 去掉方括号与端口），给只吃裸地址的字段用（UPnP `NewInternalClient`）。
std::string AddressOnly(const Endpoint& endpoint) {
  std::string text = endpoint.ToString();
  if (!text.empty() && text[0] == '[') {
    const std::size_t close = text.find(']');
    if (close != std::string::npos) {
      return text.substr(1, close - 1);
    }
  }
  const std::size_t colon = text.rfind(':');
  if (colon == std::string::npos) {
    return text;
  }
  return text.substr(0, colon);
}

}  // namespace

Task<Result<Endpoint>> Socket::LocalIpv6(CancelToken token) {
  if (token.cancelled()) {
    co_return Error(UV_ECANCELED);
  }
  // 1) 显式绑定了某个具体 IPv6（不是 `::`）→ 就用它，连回环也照原样返回（调用方自己选的路）。
  if (impl_->options.bind.valid() && impl_->options.bind.family() == AF_INET6 &&
      ClassifyIpv6Address(impl_->options.bind) != Ipv6AddressClass::kUnspecified) {
    co_return impl_->options.bind;
  }
  // 2) 否则借路由表挑。
  co_return co_await impl_->ProbeLocalIpv6(Endpoint{}, token);
}

Task<Result<nat::MappingLease>> Socket::MapPinholeAuto(nat::PortMapperOptions options,
                                                        CancelToken token) {
  if (options.upnp_ipv6_internal_client.empty()) {
    Result<Endpoint> local = Error(UV_EADDRNOTAVAIL);
    if (options.ipv6_probe_target.valid()) {
      local = co_await impl_->ProbeLocalIpv6(options.ipv6_probe_target, token);
    } else {
      local = co_await LocalIpv6(token);
    }
    if (!local) {
      co_return Error(local.error());
    }
    options.upnp_ipv6_internal_client = AddressOnly(*local);
  }
  nat::PortMappingRequest request;
  request.protocol = nat::Protocol::kUdp;
  request.internal_port = port();
  request.ipv6_pinhole = true;
  request.internal_client = options.upnp_ipv6_internal_client;
  co_return co_await MapPortAuto(std::move(request), std::move(options), token);
}

Task<Result<nat::MappingLease>> Socket::MapPortAuto(nat::PortMappingRequest request,
                                                     nat::PortMapperOptions options,
                                                     CancelToken token) {
  if (request.internal_port == 0) {
    request.internal_port = port();
  }
  if (request.internal_port != port()) {
    co_return Error(UV_EINVAL);
  }
  if (options.discovery.gateway_override.valid() == false && impl_->options.gateway.valid()) {
    options.discovery.gateway_override = impl_->options.gateway;
  }
  // IPv6 防火墙针孔：网关放行的是**本机自己的** IPv6 + 内部端口，没有外部端点，所以
  // 这里要的是本机 IPv6 地址（`internal_client` / `upnp_ipv6_internal_client`），而不是
  // IPv4 内网地址。两者都为空时在发现/发包之前就 `UV_EINVAL`，不做无意义的网关探测。
  Endpoint pinhole_local;
  if (request.ipv6_pinhole) {
    const std::string_view client = request.internal_client.empty()
                                        ? std::string_view(options.upnp_ipv6_internal_client)
                                        : std::string_view(request.internal_client);
    if (client.empty()) {
      co_return Error(UV_EINVAL);
    }
    pinhole_local = Endpoint::FromString(std::string(client).c_str(), 0);
    if (!pinhole_local.valid() || pinhole_local.family() != AF_INET6) {
      co_return Error(UV_EINVAL);
    }
    if (request.internal_client.empty()) {
      request.internal_client = std::string(client);
    }
  } else if (options.upnp_internal_client.empty()) {
    Endpoint toward;
    if (options.discovery.gateway_override.valid()) {
      toward = options.discovery.gateway_override;
    }
    if (auto local = co_await impl_->LocalIpv4Toward(toward); local) {
      options.upnp_internal_client = (*local).ToString();
      const std::size_t colon = options.upnp_internal_client.rfind(':');
      if (colon != std::string::npos) {
        options.upnp_internal_client.resize(colon);
      }
    }
  }
  std::weak_ptr<Socket> weak = shared_from_this();
  nat::PortMapperBackend backend;
  backend.map = [weak](nat::MappingProtocol protocol, const nat::MappingRequest& wire,
                       CancelToken token) -> Task<Result<nat::Mapping>> {
    auto self = weak.lock();
    if (!self) {
      co_return Error(UV_ECANCELED);
    }
    if (protocol == nat::MappingProtocol::kPcp) {
      co_return co_await self->impl_->PcpMapPort(wire.protocol, wire.suggested_external_port,
                                                 wire.lifetime_seconds, wire.filters,
                                                 std::chrono::milliseconds(250), 9, token);
    }
    if (protocol == nat::MappingProtocol::kNatPmp) {
      co_return co_await self->MapPort(wire.protocol, wire.suggested_external_port,
                                       wire.lifetime_seconds, token);
    }
    co_return Error(UV_ENOTSUP);
  };
  backend.external_address = [weak](nat::MappingProtocol protocol,
                                    CancelToken token) -> Task<Result<Endpoint>> {
    auto self = weak.lock();
    if (!self) {
      co_return Error(UV_ECANCELED);
    }
    if (protocol == nat::MappingProtocol::kNatPmp) {
      co_return co_await self->ExternalAddress(std::chrono::milliseconds(250), token);
    }
    co_return Error(UV_ENOTSUP);
  };
  auto user_updated = options.on_mapping_updated;
  auto user_lost = options.on_mapping_lost;
  std::weak_ptr<Socket> weak_sock = shared_from_this();
  options.on_mapping_updated = [weak_sock, user_updated,
                                pinhole_local](const nat::MappingLease& lease) {
    if (auto self = weak_sock.lock()) {
#if defined(UVPP_HAS_P2P_NEGOTIATION) && UVPP_HAS_P2P_NEGOTIATION
      auto candidate = lease.pinhole ? BuildPinholeCandidate(lease, pinhole_local, 1)
                                     : BuildMappingCandidate(lease, 1);
      if (candidate) {
        self->impl_->mapping_candidate = *candidate;
      } else {
        self->impl_->mapping_candidate.reset();
      }
#endif
    }
    if (user_updated) {
      user_updated(lease);
    }
  };
  options.on_mapping_lost = [weak_sock, user_lost](const nat::MappingLostEvent& event) {
    if (auto self = weak_sock.lock()) {
#if defined(UVPP_HAS_P2P_NEGOTIATION) && UVPP_HAS_P2P_NEGOTIATION
      self->impl_->mapping_candidate.reset();
#endif
      if (self->impl_->mapping_lost_callback) {
        self->impl_->mapping_lost_callback(event);
      }
    }
    if (user_lost) {
      user_lost(event);
    }
  };
  auto mapper_result = nat::PortMapper::Create(impl_->loop, std::move(options), std::move(backend));
  if (!mapper_result) {
    co_return Error(mapper_result.error());
  }
  impl_->port_mapper = *mapper_result;
  auto mapped = co_await impl_->port_mapper->Map(std::move(request), token);
#if defined(UVPP_HAS_P2P_NEGOTIATION) && UVPP_HAS_P2P_NEGOTIATION
  if (mapped) {
    auto candidate = mapped->pinhole ? BuildPinholeCandidate(*mapped, pinhole_local, 1)
                                     : BuildMappingCandidate(*mapped, 1);
    if (candidate) {
      impl_->mapping_candidate = *candidate;
    }
  }
#endif
  co_return mapped;
}

Task<Result<nat::MappingLease>> Socket::ReplacePcpFilters(
    std::vector<nat::PortMappingFilter> filters, CancelToken token) {
  if (!impl_->port_mapper) {
    co_return Error(UV_ENOENT);
  }
  co_return co_await impl_->port_mapper->ReplacePcpFilters(std::move(filters), token);
}

Task<Result<void>> Socket::ReleasePortMapping(CancelToken token) {
  if (!impl_->port_mapper) {
    co_return Result<void>{};
  }
  auto released = co_await impl_->port_mapper->Release(token);
#if defined(UVPP_HAS_P2P_NEGOTIATION) && UVPP_HAS_P2P_NEGOTIATION
  impl_->mapping_candidate.reset();
#endif
  co_return released;
}

#if defined(UVPP_HAS_P2P_NEGOTIATION) && UVPP_HAS_P2P_NEGOTIATION
std::optional<P2pCandidate> Socket::port_mapping_candidate() const {
  return impl_->mapping_candidate;
}
#endif

void Socket::SetPortMappingLostCallback(
    std::function<void(const nat::MappingLostEvent&)> callback) {
  impl_->mapping_lost_callback = std::move(callback);
}

Task<Result<stun::Behavior>> Socket::DiscoverNat(const stun::Server& server, CancelToken token) {
  if (!server.primary.valid()) {
    co_return Error(UV_EINVAL);
  }
  stun::Behavior behavior;
  UVPP_TRY(reflexive, co_await impl_->StunBindAt(server.primary, std::chrono::milliseconds(500), 3, token));
  behavior.reflexive = *reflexive;

  stun::MappingProbe probe;
  probe.to_primary = *reflexive;
  if (server.alternate_ip.valid()) {
    if (auto seen = co_await impl_->StunBindAt(server.alternate_ip, std::chrono::milliseconds(500), 3, token); seen) {
      probe.to_alternate_ip = *seen;
    } else if (seen.error() == UV_ECANCELED) {
      co_return Error(seen.error());
    }
  }
  if (server.alternate_port.valid()) {
    if (auto seen = co_await impl_->StunBindAt(server.alternate_port, std::chrono::milliseconds(500), 3, token);
        seen) {
      probe.to_alternate_port = *seen;
    } else if (seen.error() == UV_ECANCELED) {
      co_return Error(seen.error());
    }
  }
  behavior.mapping = stun::ClassifyMapping(probe);

  // Filtering needs the server to own two addresses; with one address there is no way
  // to tell "dropped" from "nobody could send it", so the field stays `kUnknown`.
  if (server.alternate_ip.valid() && server.alternate_port.valid()) {
    stun::FilteringProbe filtering;
    filtering.change_ip_probed = true;
    {
      stun::Message request(stun::MessageType::kBindingRequest, NewTransaction());
      request.SetChangeRequest(true, false);
      auto reply = co_await impl_->StunExchange(server.primary, request, std::chrono::milliseconds(500), 3, token);
      if (token.cancelled()) {
        co_return Error(UV_ECANCELED);
      }
      filtering.change_ip_answered = reply && (*reply).message.type() == stun::MessageType::kBindingSuccess &&
                                     (*reply).from != server.primary;
    }
    if (!filtering.change_ip_answered) {
      filtering.change_port_probed = true;
      stun::Message request(stun::MessageType::kBindingRequest, NewTransaction());
      request.SetChangeRequest(true, true);
      auto reply = co_await impl_->StunExchange(server.primary, request, std::chrono::milliseconds(500), 3, token);
      if (token.cancelled()) {
        co_return Error(UV_ECANCELED);
      }
      filtering.change_port_answered = reply && (*reply).message.type() == stun::MessageType::kBindingSuccess &&
                                       (*reply).from != server.primary;
    }
    behavior.filtering = stun::ClassifyFiltering(filtering);
  }
  co_return behavior;
}

Task<Result<NatReport>> Socket::Probe(const stun::Server& server, bool try_mapping, CancelToken token) {
  NatReport report;
  UVPP_TRY(behavior, co_await DiscoverNat(server, token));
  report.behavior = *behavior;
  report.reflexive = (*behavior).reflexive;
  if (try_mapping) {
    // A mapping is a different fact from a reflexive address: the latter is only valid
    // for the destination that produced it (true of every NAT that is not endpoint
    // independent), while a mapping is "the outside can open this port". Only the
    // mapping can carry a reachability claim.
    if (auto mapping = co_await MapPort(nat::Protocol::kUdp, 0, 7200, token); mapping) {
      report.mapping = *mapping;
      report.mapped = (*mapping).active();
    } else if (mapping.error() == UV_ECANCELED) {
      co_return Error(mapping.error());
    }
  }
  co_return report;
}


Task<Result<NatProfile>> Socket::DiscoverNatProfile(const stun::Server& server,
                                                     NatProbeOptions options, CancelToken token) {
  if (!server.primary.valid()) {
    co_return Error(UV_EINVAL);
  }
  if (token.cancelled()) {
    co_return Error(UV_ECANCELED);
  }

  NatProfile profile;
  const bool full_coords = server.alternate_ip.valid() && server.alternate_port.valid();
  profile.mode = full_coords || options.alternative_nodes.empty() ? ProbeMode::kRfc5780SingleNode
                                                                  : ProbeMode::kMultiNode;
  const bool profile_ipv6 = server.primary.family() == AF_INET6;
  profile.ipv6 = profile_ipv6;

  auto started_result = clock::uptime_ns();
  if (!started_result) {
    co_return Error(started_result.error());
  }
  const std::uint64_t started = *started_result;
  const std::int64_t budget_ms = std::max<std::int64_t>(1, options.total_budget.count());
  const std::int64_t per_probe_ms = std::max<std::int64_t>(1, options.per_probe_timeout.count());
  const int configured_attempts = std::clamp(options.attempts, 1, 2);
  auto elapsed_ms = [&]() -> std::int64_t {
    auto now_result = clock::uptime_ns();
    if (!now_result) {
      return budget_ms;
    }
    if (*now_result < started) {
      return 0;
    }
    return static_cast<std::int64_t>((*now_result - started) / 1'000'000ULL);
  };
  auto budget_left = [&]() -> std::int64_t { return budget_ms - elapsed_ms(); };
  auto next_timeout = [&]() -> std::int64_t {
    const std::int64_t left = budget_left();
    return left <= 0 ? 0 : std::min(per_probe_ms, left);
  };
  auto attempts_for = [&](std::int64_t timeout_ms) -> int {
    if (timeout_ms <= 0) {
      return 0;
    }
    const std::int64_t left = budget_left();
    if (left < timeout_ms) {
      return 0;
    }
    return static_cast<int>(std::min<std::int64_t>(configured_attempts, left / timeout_ms));
  };
  auto finalize = [&]() {
    profile.total_ms = static_cast<std::uint32_t>(
        std::min<std::uint64_t>(static_cast<std::uint64_t>(std::max<std::int64_t>(0, elapsed_ms())),
                                0xFFFFFFFFULL));
    auto finished = clock::uptime_ns();
    profile.probed_at_ns = finished ? *finished : started;
    profile.family = profile_ipv6 ? AF_INET6 : AF_INET;
    profile.rtt_ms = profile.p0.rtt_ms;
  };
  auto note_error = [&](int error) {
    if (profile.failure != FailureAttribution::kNone) {
      return;
    }
    if (error == UV_ETIMEDOUT) {
      profile.failure = FailureAttribution::kProbeTimeout;
    } else if (error == UV_EPROTO) {
      profile.failure = FailureAttribution::kProbeInconsistent;
    } else {
      profile.failure = FailureAttribution::kStunUnreachable;
    }
  };

  // --- P0: primary binding probe (mapping X1), also the UDP reachability gate.
  {
    const std::int64_t timeout_ms = next_timeout();
    const int attempts = attempts_for(timeout_ms);
    if (timeout_ms <= 0 || attempts <= 0) {
      profile.udp_blocked = true;
      profile.label = NatLabel::kUdpBlocked;
      profile.failure = FailureAttribution::kProbeTimeout;
      finalize();
      co_return profile;
    }
    ++profile.probes_sent;
    auto result = co_await impl_->NatProbe(server.primary, false, false,
                                           std::chrono::milliseconds(timeout_ms), attempts, token);
    if (!result) {
      if (result.error() == UV_ECANCELED) {
        co_return Error(UV_ECANCELED);
      }
      note_error(result.error());
      profile.udp_blocked = result.error() == UV_ETIMEDOUT;
      profile.label = profile.udp_blocked ? NatLabel::kUdpBlocked : NatLabel::kUnknown;
      finalize();
      co_return profile;
    }
    if (!result->response_origin_ok) {
      profile.failure = FailureAttribution::kProbeInconsistent;
      finalize();
      co_return profile;
    }
    profile.p0 = *result;
    if (!result->answered) {
      profile.failure = FailureAttribution::kProbeInconsistent;
      finalize();
      co_return profile;
    }
    ++profile.probes_answered;
    profile.valid = true;
    profile.behavior.reflexive = result->mapped;
    profile.mapped_equals_local = EndpointMatchesLocal(local_endpoint(), result->mapped);
  }

  // --- Mapping axis: X1 vs X2 (alternate IP) vs X3 (alternate port).
  stun::MappingProbe mapping_probe;
  mapping_probe.to_primary = profile.behavior.reflexive;
  const bool early_stop = profile.mapped_equals_local && options.early_stop_open;
  if (early_stop) {
    // A socket whose mapping equals its local address has no NAT on this path;
    // X2/X3 are skipped to conserve the probe budget (only filtering remains).
    profile.early_stopped = true;
    profile.behavior.mapping = stun::Mapping::kEndpointIndependent;
  } else if (full_coords) {
    bool got_alt_ip = false;
    bool got_alt_port = false;
    Endpoint mapped_alt_ip;
    Endpoint mapped_alt_port;
    {
      const std::int64_t timeout_ms = next_timeout();
      const int attempts = attempts_for(timeout_ms);
      if (timeout_ms > 0 && attempts > 0) {
        ++profile.probes_sent;
        auto result = co_await impl_->NatProbe(server.alternate_ip, false, false,
                                               std::chrono::milliseconds(timeout_ms), attempts, token);
        if (result) {
          profile.p1 = *result;
          if (result->response_origin_ok && result->answered) {
            got_alt_ip = true;
            mapped_alt_ip = result->mapped;
            ++profile.probes_answered;
          }
        } else if (result.error() == UV_ECANCELED) {
          co_return Error(UV_ECANCELED);
        } else {
          note_error(result.error());
        }
      }
    }
    {
      const std::int64_t timeout_ms = next_timeout();
      const int attempts = attempts_for(timeout_ms);
      if (timeout_ms > 0 && attempts > 0) {
        ++profile.probes_sent;
        auto result = co_await impl_->NatProbe(server.alternate_port, false, false,
                                               std::chrono::milliseconds(timeout_ms), attempts, token);
        if (result) {
          profile.p2 = *result;
          if (result->response_origin_ok && result->answered) {
            got_alt_port = true;
            mapped_alt_port = result->mapped;
            ++profile.probes_answered;
          }
        } else if (result.error() == UV_ECANCELED) {
          co_return Error(UV_ECANCELED);
        } else {
          note_error(result.error());
        }
      }
    }
    if (got_alt_ip) {
      mapping_probe.to_alternate_ip = mapped_alt_ip;
    }
    if (got_alt_port) {
      mapping_probe.to_alternate_port = mapped_alt_port;
    }
    profile.behavior.mapping = stun::ClassifyMapping(mapping_probe);
    if (profile.behavior.mapping == stun::Mapping::kUnknown &&
        profile.failure == FailureAttribution::kNone) {
      profile.failure = FailureAttribution::kProbeTimeout;
    }
  } else if (profile.mode == ProbeMode::kMultiNode && !options.alternative_nodes.empty()) {
    // Mode B: independent nodes can only classify endpoint-independent vs
    // destination-dependent mapping; filtering stays unknown by design.
    bool got_first = false;
    bool got_second = false;
    Endpoint first;
    Endpoint second;
    for (std::size_t i = 0; i < options.alternative_nodes.size() && i < 2; ++i) {
      if (!options.alternative_nodes[i].valid()) {
        continue;
      }
      const std::int64_t timeout_ms = next_timeout();
      const int attempts = attempts_for(timeout_ms);
      if (timeout_ms <= 0 || attempts <= 0) {
        break;
      }
      ++profile.probes_sent;
      auto result = co_await impl_->NatProbe(options.alternative_nodes[i], false, false,
                                             std::chrono::milliseconds(timeout_ms), attempts, token);
      if (!result) {
        if (result.error() == UV_ECANCELED) {
          co_return Error(UV_ECANCELED);
        }
        note_error(result.error());
        continue;
      }
      if (!result->response_origin_ok || !result->answered) {
        continue;
      }
      ++profile.probes_answered;
      if (i == 0 || !got_first) {
        first = result->mapped;
        got_first = true;
      } else if (!got_second) {
        second = result->mapped;
        got_second = true;
      }
    }
    if (got_first && got_second) {
      mapping_probe.to_alternate_ip = first;
      mapping_probe.to_alternate_port = second;
      profile.behavior.mapping = stun::ClassifyMapping(mapping_probe);
    } else if (got_first) {
      profile.behavior.mapping = first == profile.behavior.reflexive
                                     ? stun::Mapping::kEndpointIndependent
                                     : stun::Mapping::kAddressAndPortDependent;
    } else {
      profile.behavior.mapping = stun::Mapping::kUnknown;
      if (profile.failure == FailureAttribution::kNone) {
        profile.failure = FailureAttribution::kProbeTimeout;
      }
    }
  }

  // --- Filtering axis: P3 answers from changed IP+port; fallback P2 from same IP,
  // changed port (requires the fourth A:P2 socket on an RFC 5780 responder).
  if (full_coords) {
    stun::FilteringProbe filtering;
    bool p3_probed = false;
    bool p3_answered = false;
    bool p2_probed = false;
    bool p2_answered = false;
    bool origin_inconsistent = false;
    {
      const std::int64_t timeout_ms = next_timeout();
      const int attempts = attempts_for(timeout_ms);
      if (timeout_ms > 0 && attempts > 0) {
        p3_probed = true;
        ++profile.probes_sent;
        auto result = co_await impl_->NatProbe(server.primary, true, true,
                                               std::chrono::milliseconds(timeout_ms), attempts, token);
        if (!result) {
          if (result.error() == UV_ECANCELED) {
            co_return Error(UV_ECANCELED);
          }
          note_error(result.error());
        } else {
          profile.p3 = *result;
          if (!result->response_origin_ok) {
            origin_inconsistent = true;
          } else if (result->answered && result->from != server.primary) {
            p3_answered = true;
            ++profile.probes_answered;
          }
        }
      }
    }
    if (!p3_answered && !origin_inconsistent) {
      const std::int64_t timeout_ms = next_timeout();
      const int attempts = attempts_for(timeout_ms);
      if (timeout_ms > 0 && attempts > 0) {
        p2_probed = true;
        ++profile.probes_sent;
        auto result = co_await impl_->NatProbe(server.primary, false, true,
                                               std::chrono::milliseconds(timeout_ms), attempts, token);
        if (!result) {
          if (result.error() == UV_ECANCELED) {
            co_return Error(UV_ECANCELED);
          }
          note_error(result.error());
        } else {
          profile.filter_change_port = *result;
          if (!result->response_origin_ok) {
            origin_inconsistent = true;
          } else if (result->answered && result->from != server.primary &&
                     SameIpAddress(result->from, server.primary) &&
                     result->from.port() != server.primary.port()) {
            p2_answered = true;
            ++profile.probes_answered;
          }
        }
      }
    }
    if (origin_inconsistent) {
      profile.failure = FailureAttribution::kProbeInconsistent;
    }
    filtering.change_ip_probed = p3_probed;
    filtering.change_ip_answered = p3_answered;
    filtering.change_port_probed = p2_probed;
    filtering.change_port_answered = p2_answered;
    profile.behavior.filtering = stun::ClassifyFiltering(filtering);
    if (!p3_probed && !p2_probed && profile.failure == FailureAttribution::kNone) {
      profile.failure = FailureAttribution::kProbeTimeout;
    }
  }

  const bool v6_global =
      profile_ipv6 && ClassifyIpv6Address(profile.behavior.reflexive) == Ipv6AddressClass::kGlobalUnicast;
  profile.label = DeriveNatLabel(profile.behavior.mapping, profile.behavior.filtering,
                                 profile.mapped_equals_local, profile_ipv6, v6_global, false);
  if (profile.failure == FailureAttribution::kNone) {
    if (profile.label == NatLabel::kNat66) {
      profile.failure = FailureAttribution::kV6Nat66;
    } else if (profile.label == NatLabel::kSymmetric && !profile_ipv6) {
      profile.failure = FailureAttribution::kSymmetricV4;
    }
  }
  finalize();
  co_return profile;
}

Task<Result<NatProfile>> Socket::DiscoverNatProfileCached(const stun::Server& server,
                                                           NatProbeOptions options,
                                                           NatProfileCache& cache,
                                                           CancelToken token) {
  if (!server.primary.valid()) {
    co_return Error(UV_EINVAL);
  }
  if (token.cancelled()) {
    co_return Error(UV_ECANCELED);
  }
  auto now_result = clock::uptime_ns();
  if (!now_result) {
    co_return Error(now_result.error());
  }
  const bool ipv6 = server.primary.family() == AF_INET6;
  if (auto cached = cache.Lookup(ipv6, *now_result)) {
    co_return *cached;
  }
  auto probed = co_await DiscoverNatProfile(server, options, token);
  if (!probed) {
    co_return Error(probed.error());
  }
  auto stored_now = clock::uptime_ns();
  cache.Store(*probed, stored_now ? *stored_now : *now_result);
  co_return *probed;
}

// ---------------------------------------------------------------------------
// CookieGuard
// ---------------------------------------------------------------------------

Result<CookieGuard> CookieGuard::Create(CookieGuardOptions options) {
  if (options.window_nanos == 0 || options.large_response_threshold == 0 ||
      options.amplification_factor < 2) {
    return Error(UV_EINVAL);
  }
  if (options.secret.empty()) {
    options.secret.resize(32);
    const int rc = RandomBytes(options.secret.data(), options.secret.size());
    if (rc < 0) {
      return Error(rc);
    }
  }
  CookieGuard guard;
  guard.options_ = std::move(options);
  return guard;
}

bool CookieGuard::RequiresProbe(std::size_t request_bytes, std::size_t response_bytes) const noexcept {
  if (response_bytes <= options_.large_response_threshold) {
    return false;
  }
  return response_bytes > request_bytes * options_.amplification_factor;
}

std::string CookieGuard::Compute(const Endpoint& peer, std::uint64_t window) const {
  std::string message = options_.secret;
  message.push_back('|');
  message.append(peer.ToString());
  message.push_back('|');
  message.append(std::to_string(window));
  const std::span<const std::byte> bytes(reinterpret_cast<const std::byte*>(message.data()),
                                         message.size());
  auto digest = hash::Digest(hash::Algorithm::kSha256, bytes);
  if (!digest) {
    return {};
  }
  digest->resize(kCookieBytes);
  return *digest;
}

std::string CookieGuard::Issue(const Endpoint& peer, std::uint64_t now_nanos) {
  (void)stats_;
  ++stats_.issued;
  return Compute(peer, now_nanos / options_.window_nanos);
}

bool CookieGuard::Verify(const Endpoint& peer, std::string_view cookie, std::uint64_t now_nanos) {
  (void)stats_;
  if (cookie.size() != kCookieBytes) {
    ++stats_.rejected;
    return false;
  }
  const std::uint64_t current = now_nanos / options_.window_nanos;
  for (std::size_t back = 0; back <= options_.previous_windows && back <= current; ++back) {
    const std::string expected = Compute(peer, current - back);
    if (expected.size() != cookie.size()) {
      continue;
    }
    unsigned char diff = 0;
    for (std::size_t i = 0; i < cookie.size(); ++i) {
      diff |= static_cast<unsigned char>(expected[i] ^ cookie[i]);
    }
    if (diff == 0) {
      ++stats_.verified;
      return true;
    }
  }
  ++stats_.rejected;
  return false;
}

}  // namespace p2p
}  // namespace uvpp
