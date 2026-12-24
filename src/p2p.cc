// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/p2p.h>

#include <uvpp/hash.h>
#include <uvpp/rate_limit.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <map>
#include <optional>
#include <utility>

#include <uvpp/clock.h>
#include <uvpp/go.h>
#include <uvpp/random.h>
#include <uvpp/task.h>
#if defined(UVPP_HAS_KCP_CONV_MIGRATION) && UVPP_HAS_KCP_CONV_MIGRATION
#include <uvpp/kcp_conv.h>
#endif

namespace uvpp {
namespace p2p {
namespace {

constexpr std::uint16_t kPmpPort = 5351;
constexpr std::size_t kInboxDepth = 32;
/// Every ikcp datagram is a 24 byte header at minimum; anything shorter cannot be one.
constexpr std::size_t kKcpMinDatagram = 24;

std::uint32_t LoadLe32(const std::uint8_t* p) {
  return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
         (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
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

}  // namespace

struct Socket::Impl {
  Loop* loop = nullptr;
  P2pOptions options;
  std::shared_ptr<Udp> socket;
  Endpoint local;
  /// The one queue both waiters share. STUN and NAT-PMP probes are serialised by their
  /// callers (there is never a STUN probe and a NAT-PMP query in flight at once on the
  /// same socket), so one queue is enough and the filtering stays trivial: a waiter
  /// drops what is not its answer. Dropping is safe because the alternative - putting it
  /// back - would let a flood of foreign packets starve the real answer.
  std::shared_ptr<Channel<Inbox>> inbox;
  std::map<std::uint32_t, std::weak_ptr<KcpStream>> sessions;
  std::shared_ptr<Channel<std::shared_ptr<KcpStream>>> accept;
  bool server_mode = false;
  KcpOptions server_config;
  Endpoint gateway;
  bool gateway_resolved = false;
  P2pStats stats;
  std::optional<TokenBucket> unknown_bucket;
#if defined(UVPP_HAS_KCP_CONV_MIGRATION) && UVPP_HAS_KCP_CONV_MIGRATION
  std::shared_ptr<KcpConvNegotiator> negotiator;
  bool migration_enabled = false;
  KcpMigrationOptions migration_options;
  std::shared_ptr<KcpAuthProvider> migration_provider;
  std::map<std::uint16_t, std::shared_ptr<Channel<KcpHandshakeReply>>> pending_dials;
#endif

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
  void Forget(std::uint32_t conv) { sessions.erase(conv); }

  Task<Result<StunReply>> StunExchange(const Endpoint& to, const stun::Message& request,
                                       std::chrono::milliseconds timeout, int attempts,
                                       CancelToken token);
  Task<Result<Endpoint>> StunBindAt(const Endpoint& to, std::chrono::milliseconds timeout,
                                    int attempts, CancelToken token);
  Task<Result<Inbox>> NatQuery(std::string_view request, std::uint8_t request_opcode,
                               std::chrono::milliseconds timeout, int attempts,
                               CancelToken token);
};

void Socket::Impl::Dispatch(const Endpoint& from, std::string_view data) {
  ++stats.datagrams;
  const auto* bytes = reinterpret_cast<const std::uint8_t*>(data.data());
#if defined(UVPP_HAS_KCP_CONV_MIGRATION) && UVPP_HAS_KCP_CONV_MIGRATION
  const auto span = std::span<const std::uint8_t>(bytes, data.size());
  if (negotiator && IsKcpControl(span)) {
    ++stats.kcp;
    std::uint16_t pong_a = 0;
    bool is_pong = false;
    if (auto decoded = DecodeKcpControl(span);
        decoded && (*decoded).type == KcpControlMessage::Type::kPong) {
      is_pong = true;
      pong_a = (*decoded).a;
    }
    auto reply = negotiator->HandleControl(span, MonotonicNanos() / 1000000ull);
    if (reply.send_control && !reply.control_datagram.empty()) {
      (void)socket->TrySend(from, reply.control_datagram);
    }
    if (is_pong) {
      auto it = pending_dials.find(pong_a);
      if (it != pending_dials.end() &&
          (reply.established || reply.status == UV_ECONNREFUSED ||
           reply.status == UV_EACCES || reply.status == UV_EPROTO ||
           reply.status == UV_EEXIST || reply.status == UV_EBUSY ||
           reply.status == UV_EADDRINUSE)) {
        (void)it->second->TrySend(reply);
        pending_dials.erase(it);
      }
    }
    return;
  }
#endif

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
  // 3. KCP: conv in the first four bytes, little endian (ikcp wire order).
  if (data.size() < 8) {
    ++stats.unknown;
    (void)AllowUnclassified();
    return;
  }
  const std::uint32_t conv = LoadLe32(bytes);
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
#if defined(UVPP_HAS_KCP_CONV_MIGRATION) && UVPP_HAS_KCP_CONV_MIGRATION
  if (negotiator) session->AttachConvRegistry(negotiator->registry());
  if (migration_enabled) {
    if (!negotiator) {
      session->Abort();
      ++stats.kcp_rejected;
      return;
    }
    auto info = negotiator->registry()->FindActive(conv);
    if (!info) {
      session->Abort();
      ++stats.kcp_rejected;
      return;
    }
    if (auto rc = session->ConfigureMigration(info->peer_id, info->session_token,
                                              info->session_tag, migration_options,
                                              migration_provider);
        !rc) {
      session->Abort();
      ++stats.kcp_rejected;
      return;
    }
  }
#endif
  sessions.emplace(conv, std::weak_ptr<KcpStream>(session));
  ++stats.kcp_sessions;
  ++stats.kcp;
  (void)session->Feed(std::span<const std::uint8_t>(bytes, data.size()), from);
  (void)accept->TrySend(session);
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

Socket::Socket(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

Socket::~Socket() {
  if (impl_ && impl_->socket) {
    // Stop the receive pump before the socket dies: the callback captures this object.
    impl_->socket->RecvStop();
  }
}

Result<std::shared_ptr<Socket>> Socket::Create(Loop* loop, P2pOptions options) {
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

P2pStats Socket::stats() const { return impl_->stats; }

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
  std::uint32_t conv = 0;
  for (int attempt = 0; attempt < 16; ++attempt) {
    std::uint64_t drawn = 0;
    if (const int rc = RandomUInt64(&drawn); rc < 0) {
      co_return Error(rc);
    }
    conv = static_cast<std::uint32_t>(drawn & 0x7FFFFFFFu);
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
  std::shared_ptr<KcpStream> session = KcpStream::Adopt(impl_->socket, peer, config, conv);
  if (!session) {
    co_return Error(UV_ENOMEM);
  }
  impl_->sessions.emplace(conv, std::weak_ptr<KcpStream>(session));
  ++impl_->stats.kcp_sessions;
  co_return session;
}

void Socket::SetKcpServer(KcpOptions config, std::size_t backlog) {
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
}

#if defined(UVPP_HAS_KCP_CONV_MIGRATION) && UVPP_HAS_KCP_CONV_MIGRATION
Result<void> Socket::AttachKcpConvNegotiator(std::shared_ptr<KcpConvNegotiator> negotiator) {
  if (negotiator == nullptr || !negotiator->options().enable_conv_negotiation) {
    return Error(UV_EINVAL);
  }
  impl_->negotiator = std::move(negotiator);
  return Result<void>{};
}

Result<void> Socket::ConfigureKcpMigration(KcpMigrationOptions options,
                                           std::shared_ptr<KcpAuthProvider> provider) {
  if (impl_->negotiator == nullptr) return Error(UV_EINVAL);
  if (options.payload_auth && provider == nullptr) return Error(UV_EINVAL);
  impl_->migration_options = options;
  impl_->migration_provider = std::move(provider);
  impl_->migration_enabled = true;
  return Result<void>{};
}

Task<Result<std::shared_ptr<KcpStream>>> Socket::DialKcpNegotiated(
    Endpoint peer, KcpNegotiatedDialOptions options, CancelToken token) {
  if (impl_->negotiator == nullptr || !impl_->negotiator->options().enable_conv_negotiation ||
      !peer.valid() || options.peer_id.empty() || options.session_token.empty() ||
      options.retry_interval.count() <= 0 || options.max_attempts <= 0 ||
      (options.negotiator != nullptr && options.negotiator != impl_->negotiator)) {
    co_return Error(UV_EINVAL);
  }
  auto migration = options.migration;
  auto provider = options.provider;
  if (provider == nullptr && impl_->migration_enabled) {
    migration = impl_->migration_options;
    provider = impl_->migration_provider;
  }
  if (migration.payload_auth && provider == nullptr) {
    co_return Error(UV_EINVAL);
  }
  if (token.cancelled()) co_return Error(UV_ECANCELED);
  if (impl_->sessions.size() >= impl_->options.max_sessions) {
    co_return Error(UV_EMFILE);
  }

  auto ping = impl_->negotiator->BeginInitiator(
      options.peer_id, options.session_token, MonotonicNanos() / 1000000ull);
  if (!ping) co_return Error(ping.error());
  auto decoded = DecodeKcpControl(std::span<const std::uint8_t>(
      reinterpret_cast<const std::uint8_t*>(ping->data()), ping->size()));
  if (!decoded || (*decoded).type != KcpControlMessage::Type::kPing) {
    co_return Error(UV_EPROTO);
  }
  const std::uint16_t a = (*decoded).a;
  auto result = std::make_shared<Channel<KcpHandshakeReply>>(1);
  impl_->pending_dials.emplace(a, result);
  struct PendingGuard {
    Impl* impl;
    std::uint16_t a;
    bool armed = true;
    ~PendingGuard() {
      impl->pending_dials.erase(a);
      if (armed) impl->negotiator->CancelInitiator(a);
    }
  } guard{impl_.get(), a};

  auto timeout = impl_->negotiator->options().handshake_timeout;
  if (timeout.count() <= 0) timeout = std::chrono::milliseconds(1);
  Deadline total(impl_->loop, timeout, token);
  for (int attempt = 0; attempt < options.max_attempts; ++attempt) {
    if (token.cancelled()) co_return Error(UV_ECANCELED);
    if (total.expired()) {
      co_return Error(token.cancelled() ? UV_ECANCELED : UV_ETIMEDOUT);
    }
    if (const int sent = impl_->socket->TrySend(peer, *ping); sent < 0 && sent != UV_EAGAIN) {
      co_return Error(sent);
    }
    Deadline step(impl_->loop, options.retry_interval, total.Token());
    for (;;) {
      auto reply = co_await result->Recv(step.Token());
      if (reply) {
        if (!(*reply).established) co_return Error((*reply).status);
        if (impl_->sessions.size() >= impl_->options.max_sessions) {
          impl_->negotiator->registry()->ReleaseConv((*reply).conv);
          co_return Error(UV_EMFILE);
        }
        auto active = impl_->negotiator->registry()->FindActive((*reply).conv);
        if (!active) {
          impl_->negotiator->registry()->ReleaseConv((*reply).conv);
          co_return Error(UV_ENOENT);
        }
        auto session = KcpStream::Adopt(impl_->socket, peer, options.config, (*reply).conv);
        if (!session) {
          impl_->negotiator->registry()->ReleaseConv((*reply).conv);
          co_return Error(UV_ENOMEM);
        }
        session->AttachConvRegistry(impl_->negotiator->registry());
        if (auto rc = session->ConfigureMigration(active->peer_id, active->session_token,
                                                   active->session_tag, migration, provider);
            !rc) {
          session->Abort();
          co_return Error(rc.error());
        }
        guard.armed = false;
        impl_->sessions.emplace((*reply).conv, std::weak_ptr<KcpStream>(session));
        ++impl_->stats.kcp_sessions;
        co_return session;
      }
      if (token.cancelled()) co_return Error(UV_ECANCELED);
      if (total.expired()) {
        co_return Error(token.cancelled() ? UV_ECANCELED : UV_ETIMEDOUT);
      }
      break;  // retry window elapsed: resend Ping
    }
  }
  co_return Error(token.cancelled() ? UV_ECANCELED : UV_ETIMEDOUT);
}
#endif

Task<Result<std::shared_ptr<KcpStream>>> Socket::AcceptKcp(CancelToken token) {
  if (token.cancelled()) {
    co_return Error(UV_ECANCELED);
  }
  if (!impl_->server_mode) {
    // Nothing can ever arrive: fail fast instead of waiting for a cancel that may never
    // come. `SetKcpServer` is the fix, so say what is missing.
    co_return Error(UV_EINVAL);
  }
  UVPP_TRY(session, co_await impl_->accept->Recv(token));
  if (!*session) {
    co_return Error(UV_EOF);
  }
  co_return *session;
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
