// uvpp - Access 会话层实现（PLAN-SIGNALING §14 L3）。
//
// SPDX-License-Identifier: MIT

#include <uvpp/signaling/access_session.h>

#include <uvpp/core/clock.h>
#include <uvpp/core/hash.h>
#include <uvpp/core/loop.h>
#include <uvpp/core/util.h>
#include <uvpp/observability/log.h>
#include <uvpp/platform/random.h>
#include <uvpp/version.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <limits>
#include <map>
#include <string>
#include <string_view>
#include <utility>

namespace uvpp {
namespace signaling {
namespace {

constexpr std::size_t kTokenSecretBytes = 32;
constexpr std::size_t kHandshakeNonceBytes = 16;

std::string SessionHex(std::uint64_t session_id) {
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(session_id));
  return std::string(buf);
}

bool ParseSessionHex(std::string_view text, std::uint64_t* out) {
  if (text.size() != 16 || out == nullptr) {
    return false;
  }
  std::uint64_t value = 0;
  for (char c : text) {
    std::uint64_t digit = 0;
    if (c >= '0' && c <= '9') {
      digit = static_cast<std::uint64_t>(c - '0');
    } else if (c >= 'a' && c <= 'f') {
      digit = static_cast<std::uint64_t>(c - 'a' + 10);
    } else if (c >= 'A' && c <= 'F') {
      digit = static_cast<std::uint64_t>(c - 'A' + 10);
    } else {
      return false;
    }
    value = (value << 4) | digit;
  }
  *out = value;
  return true;
}

std::string ToLowerHex(std::string_view bytes) {
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  out.resize(bytes.size() * 2);
  for (std::size_t i = 0; i < bytes.size(); ++i) {
    const auto byte = static_cast<unsigned char>(bytes[i]);
    out[i * 2] = kHex[byte >> 4];
    out[i * 2 + 1] = kHex[byte & 0x0f];
  }
  return out;
}

bool ConstantTimeEqual(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) {
    return false;
  }
  unsigned char diff = 0;
  for (std::size_t i = 0; i < a.size(); ++i) {
    diff |= static_cast<unsigned char>(a[i] ^ b[i]);
  }
  return diff == 0;
}

Result<std::string> Sha256Hex(std::string_view input) {
  const auto* data = reinterpret_cast<const std::byte*>(input.data());
  auto digest = hash::Digest(hash::Algorithm::kSha256, std::span<const std::byte>(data, input.size()));
  if (!digest) {
    return Error(digest.error());
  }
  return ToLowerHex(*digest);
}

bool RandomBytesToString(std::size_t count, std::string* out) {
  if (out == nullptr) {
    return false;
  }
  out->assign(count, '\0');
  std::size_t produced = 0;
  while (produced < count) {
    std::uint64_t random = 0;
    if (RandomUInt64(&random) != 0) {
      return false;
    }
    for (std::size_t i = 0; i < 8 && produced < count; ++i, ++produced) {
      (*out)[produced] = static_cast<char>((random >> (i * 8)) & 0xff);
    }
  }
  return true;
}

bool RandomHexString(std::size_t bytes, std::string* out) {
  std::string raw;
  if (!RandomBytesToString(bytes, &raw)) {
    return false;
  }
  *out = ToLowerHex(raw);
  return true;
}

Result<std::string> GenerateSessionToken(std::uint64_t session_id) {
  std::string secret;
  if (!RandomHexString(kTokenSecretBytes, &secret)) {
    return Error(UV_EIO);
  }
  return SessionHex(session_id) + "." + secret;
}

bool ParseTokenSessionId(std::string_view token, std::uint64_t* session_id) {
  const auto dot = token.find('.');
  if (dot != 16 || token.size() <= dot + 1) {
    return false;
  }
  return ParseSessionHex(token.substr(0, dot), session_id);
}

std::uint32_t SecondsCeil(std::chrono::milliseconds value) {
  if (value.count() <= 0) {
    return 0;
  }
  return static_cast<std::uint32_t>((value.count() + 999) / 1000);
}

std::int64_t NowMs(const AccessSessionOptions& options) {
  return options.now_ms ? options.now_ms() : UnixMillis();
}

}  // namespace

// ---------------------------------------------------------------------------
// Keys / Store
// ---------------------------------------------------------------------------

std::string AccessSessionKeys::Session(std::uint64_t session_id) const {
  std::string key;
  key.reserve(prefix.size() + 9 + 16);
  key.append(prefix);
  key.append(":session:");
  key.append(SessionHex(session_id));
  return key;
}

Task<Result<void>> MemoryAccessSessionStore::Save(std::string_view key,
                                                  const AccessSessionRecord& record) {
  records_[std::string(key)] = record;
  co_return Result<void>{};
}

Task<Result<AccessSessionRecord>> MemoryAccessSessionStore::Load(std::string_view key) {
  auto it = records_.find(key);
  if (it == records_.end()) {
    co_return Error(UV_ENOENT);
  }
  co_return it->second;
}

Task<Result<void>> MemoryAccessSessionStore::Remove(std::string_view key) {
  records_.erase(std::string(key));
  co_return Result<void>{};
}

bool MemoryAccessSessionStore::Contains(std::string_view key) const {
  return records_.find(key) != records_.end();
}

std::optional<AccessSessionRecord> MemoryAccessSessionStore::Get(std::string_view key) const {
  auto it = records_.find(key);
  if (it == records_.end()) {
    return std::nullopt;
  }
  return it->second;
}

void MemoryAccessSessionStore::Put(std::string_view key, const AccessSessionRecord& record) {
  records_[std::string(key)] = record;
}

// ---------------------------------------------------------------------------
// MemoryAccessPeerAuthenticator
// ---------------------------------------------------------------------------

std::string MemoryAccessPeerAuthenticator::AddPeer(std::string peer_id, std::string credential) {
  if (peer_id.empty()) {
    return AddPeer(std::move(credential));
  }
  Peer peer;
  auto hashed = Sha256Hex(credential);
  peer.credential_hash = hashed ? *hashed : std::string{};
  std::string id = peer_id;
  peers_[std::move(peer_id)] = std::move(peer);
  return id;
}

std::string MemoryAccessPeerAuthenticator::AddPeer(std::string credential) {
  std::string peer_id;
  do {
    ++sequence_;
    char buf[32];
    std::snprintf(buf, sizeof(buf), "peer-%016llx",
                  static_cast<unsigned long long>(sequence_));
    peer_id = buf;
  } while (peers_.find(peer_id) != peers_.end());
  Peer peer;
  auto hashed = Sha256Hex(credential);
  peer.credential_hash = hashed ? *hashed : std::string{};
  peers_.emplace(peer_id, std::move(peer));
  return peer_id;
}

void MemoryAccessPeerAuthenticator::RetirePeer(std::string_view peer_id) {
  auto it = peers_.find(std::string(peer_id));
  if (it != peers_.end()) {
    it->second.retired = true;
  }
}

void MemoryAccessPeerAuthenticator::BanPeer(std::string_view peer_id) {
  auto it = peers_.find(std::string(peer_id));
  if (it != peers_.end()) {
    it->second.banned = true;
  }
}

void MemoryAccessPeerAuthenticator::RateLimitPeer(std::string_view peer_id,
                                                  std::uint32_t retry_after_ms) {
  auto it = peers_.find(std::string(peer_id));
  if (it != peers_.end()) {
    it->second.rate_limited = true;
    it->second.retry_after_ms = retry_after_ms;
  }
}

void MemoryAccessPeerAuthenticator::ClearRateLimit(std::string_view peer_id) {
  auto it = peers_.find(std::string(peer_id));
  if (it != peers_.end()) {
    it->second.rate_limited = false;
    it->second.retry_after_ms = 0;
  }
}

bool MemoryAccessPeerAuthenticator::HasPeer(std::string_view peer_id) const {
  return peers_.find(std::string(peer_id)) != peers_.end();
}

Task<AccessAuthDecision> MemoryAccessPeerAuthenticator::Authenticate(
    const wire::RegisterRequest& request, const wire::Header& /*header*/) {
  AccessAuthDecision decision;
  if (request.credential.empty()) {
    decision.error = wire::ErrorCode::kPeerAuthFailed;
    decision.message = "credential required";
    co_return decision;
  }
  std::string peer_id = request.peer_id;
  if (peer_id.empty()) {
    // 空 peer_id = 申领新身份（旧协议 AllocateClientId 语义）。
    auto hashed = Sha256Hex(request.credential);
    if (!hashed) {
      decision.error = wire::ErrorCode::kInternalError;
      decision.message = "hash unavailable";
      co_return decision;
    }
    do {
      ++sequence_;
      char buf[32];
      std::snprintf(buf, sizeof(buf), "peer-%016llx",
                    static_cast<unsigned long long>(sequence_));
      peer_id = buf;
    } while (peers_.find(peer_id) != peers_.end());
    Peer peer;
    peer.credential_hash = *hashed;
    peers_.emplace(peer_id, std::move(peer));
    decision.ok = true;
    decision.peer_id = peer_id;
    decision.newly_allocated = true;
    co_return decision;
  }

  auto it = peers_.find(peer_id);
  if (it == peers_.end()) {
    decision.error = wire::ErrorCode::kPeerAuthFailed;
    decision.message = "unknown peer";
    co_return decision;
  }
  const Peer& peer = it->second;
  if (peer.retired) {
    decision.error = wire::ErrorCode::kPeerIdRetired;
    decision.message = "peer id retired";
    co_return decision;
  }
  if (peer.banned) {
    decision.error = wire::ErrorCode::kPeerBanned;
    decision.message = "peer banned";
    co_return decision;
  }
  if (peer.rate_limited) {
    decision.error = wire::ErrorCode::kPeerRateLimited;
    decision.message = "peer rate limited";
    decision.retryable = true;
    decision.retry_after_ms = peer.retry_after_ms;
    co_return decision;
  }
  auto hashed = Sha256Hex(request.credential);
  if (!hashed || !ConstantTimeEqual(*hashed, peer.credential_hash)) {
    decision.error = wire::ErrorCode::kPeerAuthFailed;
    decision.message = "credential mismatch";
    co_return decision;
  }
  decision.ok = true;
  decision.peer_id = peer_id;
  co_return decision;
}

// ---------------------------------------------------------------------------
// AccessSessionService
// ---------------------------------------------------------------------------

struct AccessSessionService::Impl {
  struct Counters {
    std::atomic<std::uint64_t> handshakes{0};
    std::atomic<std::uint64_t> handshake_failures{0};
    std::atomic<std::uint64_t> registers{0};
    std::atomic<std::uint64_t> register_failures{0};
    std::atomic<std::uint64_t> idempotent_registers{0};
    std::atomic<std::uint64_t> token_renewals{0};
    std::atomic<std::uint64_t> sessions_issued{0};
    std::atomic<std::uint64_t> heartbeats{0};
    std::atomic<std::uint64_t> malformed{0};
    std::atomic<std::uint64_t> error_protocol_version{0};
    std::atomic<std::uint64_t> error_handshake_failed{0};
    std::atomic<std::uint64_t> error_peer_auth_failed{0};
    std::atomic<std::uint64_t> error_peer_id_retired{0};
    std::atomic<std::uint64_t> error_peer_rate_limited{0};
    std::atomic<std::uint64_t> error_peer_banned{0};
    std::atomic<std::uint64_t> error_session_invalid{0};
    std::atomic<std::uint64_t> error_session_expired{0};
    std::atomic<std::uint64_t> error_rate_limited{0};
    std::atomic<std::uint64_t> error_internal{0};
  };

  enum class Phase : std::uint8_t { kNew = 0, kHandshaked = 1, kRegistered = 2 };

  struct ConnectionState {
    Phase phase = Phase::kNew;
    std::string server_nonce;
    std::string session_challenge;
    std::string client_nonce;
    std::string peer_id;
    std::uint64_t session_id = 0;
    std::uint64_t last_seq = 0;
    std::uint32_t send_queue_depth = 0;
    std::uint64_t next_packet_id = 1;
    std::uint64_t next_server_seq = 1;
  };

  struct IdempotentRegister {
    wire::RegisterResponse response;
    std::string peer_id;
    std::int64_t expires_at_ms = 0;
  };

  Impl(Loop* loop_in, AccessSessionOptions options_in,
       std::shared_ptr<AccessPeerAuthenticator> authenticator_in,
       std::shared_ptr<AccessSessionStore> store_in)
      : loop(loop_in),
        options(std::move(options_in)),
        authenticator(std::move(authenticator_in)),
        store(std::move(store_in)) {}

  std::int64_t Now() const { return NowMs(options); }

  std::uint64_t NewSessionId() {
    do {
      ++next_session_id;
    } while (next_session_id == 0);
    return next_session_id;
  }

  void BumpError(wire::ErrorCode code) {
    Counters& c = counters;
    switch (code) {
      case wire::ErrorCode::kProtocolVersionUnsupported:
        c.error_protocol_version.fetch_add(1, std::memory_order_relaxed);
        break;
      case wire::ErrorCode::kHandshakeFailed:
        c.error_handshake_failed.fetch_add(1, std::memory_order_relaxed);
        break;
      case wire::ErrorCode::kPeerAuthFailed:
        c.error_peer_auth_failed.fetch_add(1, std::memory_order_relaxed);
        break;
      case wire::ErrorCode::kPeerIdRetired:
        c.error_peer_id_retired.fetch_add(1, std::memory_order_relaxed);
        break;
      case wire::ErrorCode::kPeerRateLimited:
        c.error_peer_rate_limited.fetch_add(1, std::memory_order_relaxed);
        break;
      case wire::ErrorCode::kPeerBanned:
        c.error_peer_banned.fetch_add(1, std::memory_order_relaxed);
        break;
      case wire::ErrorCode::kSessionInvalid:
        c.error_session_invalid.fetch_add(1, std::memory_order_relaxed);
        break;
      case wire::ErrorCode::kSessionExpired:
        c.error_session_expired.fetch_add(1, std::memory_order_relaxed);
        break;
      case wire::ErrorCode::kRateLimited:
        c.error_rate_limited.fetch_add(1, std::memory_order_relaxed);
        break;
      case wire::ErrorCode::kInternalError:
        c.error_internal.fetch_add(1, std::memory_order_relaxed);
        break;
      default:
        break;
    }
  }

  Result<void> SendTyped(const std::shared_ptr<AccessConnection>& connection,
                         ConnectionState& state, wire::PacketType type,
                         const wire::Header& request_header,
                         std::uint64_t session_id, std::string payload) const {
    wire::Packet packet;
    auto& header = packet.header;
    header.packet_id = state.next_packet_id++;
    header.version = wire::kProtocolVersion;
    header.type = type;
    header.tenant_id = request_header.tenant_id;
    header.app_id = request_header.app_id;
    header.request_id = request_header.request_id;
    header.session_id = session_id;
    header.flags = 0;
    header.payload_encoding = wire::kPayloadProtobuf;
    header.timestamp_ms = Now();
    header.trace_id = request_header.trace_id;
    packet.payload = std::move(payload);
    return connection->SendPacket(packet, false);
  }

  void SendFailure(const std::shared_ptr<AccessConnection>& connection,
                   const wire::Header& request_header, wire::ErrorCode code,
                   std::string message, bool retryable = false,
                   std::uint32_t retry_after_ms = 0, bool close_after_flush = false) {
    BumpError(code);
    (void)connection->SendError(code, message, request_header.request_id, retryable,
                                retry_after_ms);
    if (close_after_flush) {
      connection->CloseAfterFlush();
    }
  }

  void PruneIdempotency(std::int64_t now) {
    for (auto it = idempotent.begin(); it != idempotent.end();) {
      if (it->second.expires_at_ms <= now) {
        it = idempotent.erase(it);
      } else {
        ++it;
      }
    }
    while (options.max_register_idempotency_entries > 0 &&
           idempotent.size() >= options.max_register_idempotency_entries) {
      // map 以键排序而非插入时间；淘汰最早过期的一条足够保持有界。
      auto oldest = idempotent.begin();
      for (auto it = idempotent.begin(); it != idempotent.end(); ++it) {
        if (it->second.expires_at_ms < oldest->second.expires_at_ms) {
          oldest = it;
        }
      }
      idempotent.erase(oldest);
    }
  }

  Loop* loop;
  AccessSessionOptions options;
  std::shared_ptr<AccessPeerAuthenticator> authenticator;
  std::shared_ptr<AccessSessionStore> store;
  Counters counters;
  std::map<std::uint64_t, ConnectionState> connections;
  std::map<std::string, IdempotentRegister, std::less<>> idempotent;
  std::uint64_t next_session_id = 0;
};

AccessSessionService::AccessSessionService() = default;
AccessSessionService::~AccessSessionService() = default;

Result<std::shared_ptr<AccessSessionService>> AccessSessionService::Create(
    Loop* loop, AccessSessionOptions options,
    std::shared_ptr<AccessPeerAuthenticator> authenticator,
    std::shared_ptr<AccessSessionStore> store) {
  if (loop == nullptr) {
    return Error(UV_EINVAL);
  }
  if (options.server_version == 0) {
    options.server_version = static_cast<std::uint32_t>(UVPP_VERSION_NUMBER);
  }
  if (options.heartbeat_interval.count() < 0 || options.heartbeat_timeout.count() < 0) {
    return Error(UV_EINVAL);
  }
  if (options.session_token_ttl.count() <= 0) {
    return Error(UV_EINVAL);
  }
  if (options.session_token_renew_before.count() < 0) {
    options.session_token_renew_before = std::chrono::milliseconds{0};
  }
  if (options.register_idempotency_ttl.count() < 0) {
    options.register_idempotency_ttl = std::chrono::milliseconds{0};
  }
  if (!store) {
    store = std::make_shared<MemoryAccessSessionStore>();
  }
  std::shared_ptr<AccessSessionService> service(new AccessSessionService());
  service->impl_ = std::make_shared<Impl>(loop, std::move(options), std::move(authenticator),
                                          std::move(store));
  std::uint64_t seed = 0;
  if (RandomUInt64(&seed) != 0) {
    seed = static_cast<std::uint64_t>(UnixMillis());
  }
  service->impl_->next_session_id = seed & 0xffffffff00000000ULL;
  return service;
}

AccessPacketHandler AccessSessionService::Handler() {
  std::weak_ptr<AccessSessionService> weak = shared_from_this();
  return [weak](std::shared_ptr<AccessConnection> connection,
                wire::Packet packet) -> Task<void> {
    auto self = weak.lock();
    if (!self) {
      co_return;
    }
    co_await self->Handle(std::move(connection), std::move(packet));
  };
}

Task<void> AccessSessionService::Handle(std::shared_ptr<AccessConnection> connection,
                                        wire::Packet packet) {
  if (!connection || !impl_) {
    co_return;
  }
  auto& impl = *impl_;
  const auto& header = packet.header;

  // 版本/编码校验（L2 也会拦；这里保证服务被直接调用时语义一致）。
  const std::uint32_t version_error = wire::CheckPacketVersion(header);
  if (version_error != 0) {
    impl.SendFailure(connection, header, wire::ErrorCode::kProtocolVersionUnsupported,
                     "unsupported protocol version", false, 0, true);
    co_return;
  }

  auto state_it = impl.connections.find(connection->id());
  if (state_it == impl.connections.end()) {
    state_it = impl.connections.emplace(connection->id(), Impl::ConnectionState{}).first;
  }
  auto& state = state_it->second;
  const std::int64_t now = impl.Now();

  if (header.type == wire::PacketType::kHandshakeRequest) {
    if (state.phase == Impl::Phase::kRegistered) {
      impl.SendFailure(connection, header, wire::ErrorCode::kHandshakeFailed,
                       "handshake after register", false, 0, true);
      co_return;
    }
    auto request = wire::DecodeHandshakeRequest(packet.payload);
    if (!request) {
      impl.counters.malformed.fetch_add(1, std::memory_order_relaxed);
      impl.SendFailure(connection, header, wire::ErrorCode::kHandshakeFailed,
                       "malformed handshake request", false, 0, true);
      co_return;
    }

    std::string server_nonce;
    std::string challenge;
    if (!RandomBytesToString(kHandshakeNonceBytes, &server_nonce) ||
        !RandomHexString(kHandshakeNonceBytes, &challenge)) {
      impl.SendFailure(connection, header, wire::ErrorCode::kInternalError,
                       "no entropy");
      co_return;
    }

    state.phase = Impl::Phase::kHandshaked;
    state.server_nonce = server_nonce;
    state.session_challenge = challenge;
    state.client_nonce = request->nonce;
    state.peer_id.clear();
    state.session_id = 0;
    state.last_seq = 0;
    state.send_queue_depth = 0;
    state.next_server_seq = 1;

    wire::HandshakeResponse response;
    response.server_version = impl.options.server_version;
    response.server_time_ms = now;
    response.heartbeat_interval_sec = SecondsCeil(impl.options.heartbeat_interval);
    response.heartbeat_timeout_sec = SecondsCeil(impl.options.heartbeat_timeout);
    response.max_frame_bytes = static_cast<std::uint32_t>(
        std::min<std::size_t>(impl.options.max_frame_bytes,
                              std::numeric_limits<std::uint32_t>::max()));
    response.server_nonce = server_nonce;
    response.supported_compressions = impl.options.supported_compressions;
    response.session_challenge = challenge;
    auto encoded = wire::EncodeHandshakeResponse(response);
    if (!encoded) {
      impl.SendFailure(connection, header, wire::ErrorCode::kInternalError,
                       "handshake response encode failed");
      co_return;
    }
    auto sent = impl.SendTyped(connection, state, wire::PacketType::kHandshakeResponse,
                               header, 0, std::move(*encoded));
    if (!sent) {
      impl.SendFailure(connection, header, wire::ErrorCode::kInternalError,
                       "handshake response send failed");
      co_return;
    }
    impl.counters.handshakes.fetch_add(1, std::memory_order_relaxed);
    co_return;
  }

  if (header.type == wire::PacketType::kRegisterRequest) {
    if (state.phase == Impl::Phase::kNew) {
      impl.counters.handshake_failures.fetch_add(1, std::memory_order_relaxed);
      impl.SendFailure(connection, header, wire::ErrorCode::kHandshakeFailed,
                       "handshake required before register", false, 0, true);
      co_return;
    }
    auto request = wire::DecodeRegisterRequest(packet.payload);
    if (!request) {
      impl.counters.malformed.fetch_add(1, std::memory_order_relaxed);
      impl.SendFailure(connection, header, wire::ErrorCode::kHandshakeFailed,
                       "malformed register request", false, 0, true);
      co_return;
    }

    // 1) client_register_id 幂等：同一 ID 的重复 Register 直接回放原响应。
    if (!request->client_register_id.empty()) {
      auto idem_it = impl.idempotent.find(request->client_register_id);
      if (idem_it != impl.idempotent.end() &&
          idem_it->second.expires_at_ms > now) {
        if (!request->peer_id.empty() &&
            request->peer_id != idem_it->second.peer_id) {
          impl.counters.register_failures.fetch_add(1, std::memory_order_relaxed);
          impl.SendFailure(connection, header, wire::ErrorCode::kPeerAuthFailed,
                           "client_register_id peer mismatch");
          co_return;
        }
        state.phase = Impl::Phase::kRegistered;
        state.peer_id = idem_it->second.peer_id;
        state.session_id = idem_it->second.response.session_id;
        connection->BindIdentity(state.peer_id, state.session_id);
        auto encoded = wire::EncodeRegisterResponse(idem_it->second.response);
        if (!encoded) {
          impl.SendFailure(connection, header, wire::ErrorCode::kInternalError,
                           "register response encode failed");
          co_return;
        }
        auto sent = impl.SendTyped(connection, state, wire::PacketType::kRegisterResponse,
                                   header, state.session_id, std::move(*encoded));
        if (!sent) {
          impl.SendFailure(connection, header, wire::ErrorCode::kInternalError,
                           "register response send failed");
          co_return;
        }
        impl.counters.idempotent_registers.fetch_add(1, std::memory_order_relaxed);
        // 业务事件（低频）：注册成功一行，`register.replay` 区分幂等回放与首次注册。
        if (log::Logger& lg = log::Default(); lg.Enabled(log::Level::kInfo, "signaling.register")) {
          const log::FieldValue fields[] = {
              log::Field("peer.id", state.peer_id),
              log::Field("session.id", static_cast<std::int64_t>(state.session_id)),
              log::Field("register.replay", true),
              log::Field("register.client_id", request->client_register_id),
              log::Field("endpoint.count",
                         static_cast<std::int64_t>(idem_it->second.response.endpoints.size())),
          };
          lg.LogWithFields(log::Level::kInfo, "signaling.register", "register replayed", fields);
        }
        co_return;
      }
      if (idem_it != impl.idempotent.end()) {
        impl.idempotent.erase(idem_it);
      }
    }

    AccessSessionRecord record;
    std::string response_token;
    bool used_session_token = !request->session_token.empty();

    if (used_session_token) {
      std::uint64_t token_session_id = 0;
      if (!ParseTokenSessionId(request->session_token, &token_session_id)) {
        impl.counters.register_failures.fetch_add(1, std::memory_order_relaxed);
        impl.SendFailure(connection, header, wire::ErrorCode::kSessionInvalid,
                         "malformed session token");
        co_return;
      }
      auto loaded = co_await impl.store->Load(impl.options.keys.Session(token_session_id));
      if (!loaded) {
        impl.counters.register_failures.fetch_add(1, std::memory_order_relaxed);
        if (loaded.error() == UV_ENOENT) {
          impl.SendFailure(connection, header, wire::ErrorCode::kSessionInvalid,
                           "session not found");
        } else {
          impl.SendFailure(connection, header, wire::ErrorCode::kInternalError,
                           "session store load failed");
        }
        co_return;
      }
      record = *loaded;
      auto presented_hash = Sha256Hex(request->session_token);
      if (!presented_hash ||
          !ConstantTimeEqual(*presented_hash, record.token_hash)) {
        impl.counters.register_failures.fetch_add(1, std::memory_order_relaxed);
        impl.SendFailure(connection, header, wire::ErrorCode::kSessionInvalid,
                         "session token mismatch");
        co_return;
      }
      if (record.revoked || record.expires_at_ms <= now) {
        impl.counters.register_failures.fetch_add(1, std::memory_order_relaxed);
        impl.SendFailure(connection, header, wire::ErrorCode::kSessionExpired,
                         "session expired");
        co_return;
      }
      if (!request->peer_id.empty() && request->peer_id != record.peer_id) {
        impl.counters.register_failures.fetch_add(1, std::memory_order_relaxed);
        impl.SendFailure(connection, header, wire::ErrorCode::kSessionInvalid,
                         "session peer mismatch");
        co_return;
      }
      if (record.session_id == 0) {
        record.session_id = token_session_id;
      }
      if (record.session_id != token_session_id) {
        impl.counters.register_failures.fetch_add(1, std::memory_order_relaxed);
        impl.SendFailure(connection, header, wire::ErrorCode::kSessionInvalid,
                         "session id mismatch");
        co_return;
      }
      record.device_id = request->device_id;
      record.platform = request->platform;
      record.region = request->region;
      record.isp = request->isp;
      record.observed_endpoint.host = connection->peer_name();
      record.observed_endpoint.port = connection->peer_endpoint().port();
      record.observed_name = connection->peer_name();

      const std::int64_t remaining = record.expires_at_ms - now;
      const bool renew =
          remaining <= impl.options.session_token_renew_before.count();
      if (renew) {
        auto fresh = GenerateSessionToken(record.session_id);
        if (!fresh) {
          impl.SendFailure(connection, header, wire::ErrorCode::kInternalError,
                           "token generation failed");
          co_return;
        }
        auto fresh_hash = Sha256Hex(*fresh);
        if (!fresh_hash) {
          impl.SendFailure(connection, header, wire::ErrorCode::kInternalError,
                           "token hash failed");
          co_return;
        }
        record.token_hash = *fresh_hash;
        record.issued_at_ms = now;
        record.expires_at_ms = now + impl.options.session_token_ttl.count();
        response_token = *fresh;
        impl.counters.token_renewals.fetch_add(1, std::memory_order_relaxed);
      } else {
        response_token = request->session_token;
      }
      auto saved = co_await impl.store->Save(impl.options.keys.Session(record.session_id),
                                             record);
      if (!saved) {
        impl.SendFailure(connection, header, wire::ErrorCode::kInternalError,
                         "session store save failed");
        co_return;
      }
    } else {
      if (!impl.authenticator || request->credential.empty()) {
        impl.counters.register_failures.fetch_add(1, std::memory_order_relaxed);
        impl.SendFailure(connection, header, wire::ErrorCode::kPeerAuthFailed,
                         "credential required");
        co_return;
      }
      auto decision = co_await impl.authenticator->Authenticate(*request, header);
      if (!decision.ok) {
        const auto code = decision.error == wire::ErrorCode::kUnspecified
                              ? wire::ErrorCode::kPeerAuthFailed
                              : decision.error;
        impl.counters.register_failures.fetch_add(1, std::memory_order_relaxed);
        impl.SendFailure(connection, header, code,
                         decision.message.empty() ? "peer auth failed" : decision.message,
                         decision.retryable, decision.retry_after_ms);
        co_return;
      }
      std::string peer_id = decision.peer_id;
      if (peer_id.empty()) {
        peer_id = request->peer_id;
      }
      if (peer_id.empty()) {
        impl.counters.register_failures.fetch_add(1, std::memory_order_relaxed);
        impl.SendFailure(connection, header, wire::ErrorCode::kPeerAuthFailed,
                         "authenticator returned empty peer id");
        co_return;
      }

      const std::uint64_t session_id = impl.NewSessionId();
      auto token = GenerateSessionToken(session_id);
      if (!token) {
        impl.SendFailure(connection, header, wire::ErrorCode::kInternalError,
                         "token generation failed");
        co_return;
      }
      auto hashed = Sha256Hex(*token);
      if (!hashed) {
        impl.SendFailure(connection, header, wire::ErrorCode::kInternalError,
                         "token hash failed");
        co_return;
      }
      record.peer_id = std::move(peer_id);
      record.session_id = session_id;
      record.token_hash = *hashed;
      record.issued_at_ms = now;
      record.expires_at_ms = now + impl.options.session_token_ttl.count();
      record.revoked = false;
      record.tenant_id = header.tenant_id;
      record.app_id = header.app_id;
      record.device_id = request->device_id;
      record.platform = request->platform;
      record.region = request->region;
      record.isp = request->isp;
      record.observed_endpoint.host = connection->peer_name();
      record.observed_endpoint.port = connection->peer_endpoint().port();
      record.observed_name = connection->peer_name();
      auto saved = co_await impl.store->Save(impl.options.keys.Session(session_id),
                                             record);
      if (!saved) {
        impl.SendFailure(connection, header, wire::ErrorCode::kInternalError,
                         "session store save failed");
        co_return;
      }
      response_token = *token;
      impl.counters.sessions_issued.fetch_add(1, std::memory_order_relaxed);
    }

    state.phase = Impl::Phase::kRegistered;
    state.peer_id = record.peer_id;
    state.session_id = record.session_id;
    state.last_seq = request->last_seq;
    connection->BindIdentity(state.peer_id, state.session_id);

    wire::RegisterResponse response;
    response.session_token = response_token;
    response.session_id = record.session_id;
    response.server_time_ms = now;
    response.heartbeat_interval_sec = SecondsCeil(impl.options.heartbeat_interval);
    response.heartbeat_timeout_sec = SecondsCeil(impl.options.heartbeat_timeout);
    response.endpoint_list_version = impl.options.endpoint_list_version;
    response.endpoints = impl.options.endpoints;
    response.resync_required = false;
    response.tenant_config = impl.options.tenant_config;

    if (!request->client_register_id.empty()) {
      impl.PruneIdempotency(now);
      Impl::IdempotentRegister cached;
      cached.response = response;
      cached.peer_id = state.peer_id;
      cached.expires_at_ms = now + impl.options.register_idempotency_ttl.count();
      impl.idempotent[request->client_register_id] = std::move(cached);
    }

    auto encoded = wire::EncodeRegisterResponse(response);
    if (!encoded) {
      impl.SendFailure(connection, header, wire::ErrorCode::kInternalError,
                       "register response encode failed");
      co_return;
    }
    auto sent = impl.SendTyped(connection, state, wire::PacketType::kRegisterResponse,
                               header, state.session_id, std::move(*encoded));
    if (!sent) {
      impl.SendFailure(connection, header, wire::ErrorCode::kInternalError,
                       "register response send failed");
      co_return;
    }
    impl.counters.registers.fetch_add(1, std::memory_order_relaxed);
    if (log::Logger& lg = log::Default(); lg.Enabled(log::Level::kInfo, "signaling.register")) {
      const log::FieldValue fields[] = {
          log::Field("peer.id", state.peer_id),
          log::Field("session.id", static_cast<std::int64_t>(state.session_id)),
          log::Field("register.replay", false),
          log::Field("register.client_id", request->client_register_id),
          log::Field("endpoint.count", static_cast<std::int64_t>(response.endpoints.size())),
          log::Field("endpoint.version",
                     static_cast<std::int64_t>(response.endpoint_list_version)),
          log::Field("register.resync_required", response.resync_required),
      };
      lg.LogWithFields(log::Level::kInfo, "signaling.register", "registered", fields);
    }
    co_return;
  }

  if (header.type == wire::PacketType::kHeartbeatRequest) {
    if (state.phase != Impl::Phase::kRegistered) {
      impl.SendFailure(connection, header, wire::ErrorCode::kSessionInvalid,
                       "heartbeat before register");
      co_return;
    }
    auto request = wire::DecodeHeartbeatRequest(packet.payload);
    if (!request) {
      impl.counters.malformed.fetch_add(1, std::memory_order_relaxed);
      impl.SendFailure(connection, header, wire::ErrorCode::kHandshakeFailed,
                       "malformed heartbeat request");
      co_return;
    }
    state.last_seq = request->last_seq;
    state.send_queue_depth = request->send_queue_depth;

    wire::HeartbeatResponse response;
    response.server_time_ms = now;
    response.server_seq = state.next_server_seq++;
    response.heartbeat_interval_sec = SecondsCeil(impl.options.heartbeat_interval);
    auto encoded = wire::EncodeHeartbeatResponse(response);
    if (!encoded) {
      impl.SendFailure(connection, header, wire::ErrorCode::kInternalError,
                       "heartbeat response encode failed");
      co_return;
    }
    auto sent = impl.SendTyped(connection, state, wire::PacketType::kHeartbeatResponse,
                               header, state.session_id, std::move(*encoded));
    if (!sent) {
      impl.SendFailure(connection, header, wire::ErrorCode::kInternalError,
                       "heartbeat response send failed");
      co_return;
    }
    impl.counters.heartbeats.fetch_add(1, std::memory_order_relaxed);
    co_return;
  }

  // 其余类型（TenantMessage/PushDeliver/...）属于后续路由层，本层不消费也不回包。
  co_return;
}

void AccessSessionService::ForgetConnection(std::uint64_t connection_id) {
  if (!impl_) {
    return;
  }
  impl_->connections.erase(connection_id);
}

std::optional<AccessConnectionSession> AccessSessionService::Connection(
    std::uint64_t connection_id) const {
  if (!impl_) {
    return std::nullopt;
  }
  auto it = impl_->connections.find(connection_id);
  if (it == impl_->connections.end()) {
    return std::nullopt;
  }
  AccessConnectionSession snapshot;
  snapshot.handshaked = it->second.phase != Impl::Phase::kNew;
  snapshot.registered = it->second.phase == Impl::Phase::kRegistered;
  snapshot.peer_id = it->second.peer_id;
  snapshot.session_id = it->second.session_id;
  snapshot.last_seq = it->second.last_seq;
  snapshot.send_queue_depth = it->second.send_queue_depth;
  snapshot.next_packet_id = it->second.next_packet_id;
  return snapshot;
}

AccessSessionStats AccessSessionService::stats() const {
  AccessSessionStats stats;
  if (!impl_) {
    return stats;
  }
  const auto& c = impl_->counters;
  stats.handshakes = c.handshakes.load(std::memory_order_relaxed);
  stats.handshake_failures = c.handshake_failures.load(std::memory_order_relaxed);
  stats.registers = c.registers.load(std::memory_order_relaxed);
  stats.register_failures = c.register_failures.load(std::memory_order_relaxed);
  stats.idempotent_registers = c.idempotent_registers.load(std::memory_order_relaxed);
  stats.token_renewals = c.token_renewals.load(std::memory_order_relaxed);
  stats.sessions_issued = c.sessions_issued.load(std::memory_order_relaxed);
  stats.heartbeats = c.heartbeats.load(std::memory_order_relaxed);
  stats.malformed = c.malformed.load(std::memory_order_relaxed);
  stats.error_protocol_version = c.error_protocol_version.load(std::memory_order_relaxed);
  stats.error_handshake_failed = c.error_handshake_failed.load(std::memory_order_relaxed);
  stats.error_peer_auth_failed = c.error_peer_auth_failed.load(std::memory_order_relaxed);
  stats.error_peer_id_retired = c.error_peer_id_retired.load(std::memory_order_relaxed);
  stats.error_peer_rate_limited = c.error_peer_rate_limited.load(std::memory_order_relaxed);
  stats.error_peer_banned = c.error_peer_banned.load(std::memory_order_relaxed);
  stats.error_session_invalid = c.error_session_invalid.load(std::memory_order_relaxed);
  stats.error_session_expired = c.error_session_expired.load(std::memory_order_relaxed);
  stats.error_rate_limited = c.error_rate_limited.load(std::memory_order_relaxed);
  stats.error_internal = c.error_internal.load(std::memory_order_relaxed);
  return stats;
}

const AccessSessionOptions& AccessSessionService::options() const noexcept {
  static const AccessSessionOptions kEmpty;
  return impl_ ? impl_->options : kEmpty;
}

const AccessSessionKeys& AccessSessionService::keys() const noexcept {
  return options().keys;
}

std::shared_ptr<AccessSessionStore> AccessSessionService::store() const {
  return impl_ ? impl_->store : nullptr;
}

Loop* AccessSessionService::loop() const noexcept {
  return impl_ ? impl_->loop : nullptr;
}

}  // namespace signaling
}  // namespace uvpp
