// uvpp - 信令安全与限流护栏实现（PLAN-SIGNALING §14 L8）。
//
// SPDX-License-Identifier: MIT

#include <uvpp/signaling/guard.h>

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace uvpp {
namespace signaling {
namespace {

std::uint64_t SplitMix64(std::uint64_t* state) {
  std::uint64_t z = (*state += 0x9E3779B97F4A7C15ULL);
  z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
  z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
  return z ^ (z >> 31);
}

std::string Hex64(std::uint64_t value, int width) {
  char buffer[32];
  std::snprintf(buffer, sizeof(buffer), "%016llx",
                static_cast<unsigned long long>(value));
  std::string text(buffer);
  if (width > 0 && static_cast<std::size_t>(width) < text.size()) {
    text.erase(0, text.size() - static_cast<std::size_t>(width));
  }
  return text;
}

bool IsHex(std::string_view text) {
  if (text.empty()) return false;
  for (char ch : text) {
    const bool digit = ch >= '0' && ch <= '9';
    const bool lower = ch >= 'a' && ch <= 'f';
    const bool upper = ch >= 'A' && ch <= 'F';
    if (!digit && !lower && !upper) return false;
  }
  return true;
}

const char* PacketTypeName(std::uint32_t type) {
  switch (type) {
    case static_cast<std::uint32_t>(wire::PacketType::kUnspecified):
      return "Unspecified";
    case static_cast<std::uint32_t>(wire::PacketType::kHandshakeRequest):
      return "HandshakeRequest";
    case static_cast<std::uint32_t>(wire::PacketType::kHandshakeResponse):
      return "HandshakeResponse";
    case static_cast<std::uint32_t>(wire::PacketType::kRegisterRequest):
      return "RegisterRequest";
    case static_cast<std::uint32_t>(wire::PacketType::kRegisterResponse):
      return "RegisterResponse";
    case static_cast<std::uint32_t>(wire::PacketType::kHeartbeatRequest):
      return "HeartbeatRequest";
    case static_cast<std::uint32_t>(wire::PacketType::kHeartbeatResponse):
      return "HeartbeatResponse";
    case static_cast<std::uint32_t>(wire::PacketType::kTenantMessage):
      return "TenantMessage";
    case static_cast<std::uint32_t>(wire::PacketType::kPushDeliver):
      return "PushDeliver";
    case static_cast<std::uint32_t>(wire::PacketType::kMigrateNotify):
      return "MigrateNotify";
    case static_cast<std::uint32_t>(wire::PacketType::kKickNotify):
      return "KickNotify";
    case static_cast<std::uint32_t>(wire::PacketType::kConfigPush):
      return "ConfigPush";
    case static_cast<std::uint32_t>(wire::PacketType::kAck):
      return "Ack";
    case static_cast<std::uint32_t>(wire::PacketType::kError):
      return "Error";
    default:
      return "Unknown";
  }
}

std::uint32_t ToRetryAfterMs(double deficit, double rate_per_second) {
  if (!(rate_per_second > 0.0) || !(deficit > 0.0)) return 1;
  const double ms = std::ceil(deficit / rate_per_second * 1000.0);
  if (ms < 1.0) return 1;
  if (ms > 3600000.0) return 3600000;
  return static_cast<std::uint32_t>(ms);
}

}  // namespace

// ---------------------------------------------------------------------------
// 三档限流
// ---------------------------------------------------------------------------

const char* GuardTierName(GuardTier tier) noexcept {
  switch (tier) {
    case GuardTier::kConnection:
      return "connection";
    case GuardTier::kTenant:
      return "tenant";
    case GuardTier::kServer:
      return "server";
  }
  return "unknown";
}

ThreeTierRateLimiter::ThreeTierRateLimiter(ThreeTierRateLimitOptions options)
    : options_(options) {}

double ThreeTierRateLimiter::Refill(const TierRateLimit& limit, Bucket* bucket,
                                   std::uint64_t now_ms) {
  if (bucket->last_ms == 0) {
    bucket->tokens = limit.burst;
    bucket->last_ms = now_ms;
    bucket->last_used_ms = now_ms;
    return bucket->tokens;
  }
  if (now_ms > bucket->last_ms) {
    const double elapsed_ms = static_cast<double>(now_ms - bucket->last_ms);
    bucket->tokens =
        std::min(limit.burst, bucket->tokens + elapsed_ms * limit.rate_per_second / 1000.0);
    bucket->last_ms = now_ms;
  }
  bucket->last_used_ms = now_ms;
  return bucket->tokens;
}

ThreeTierRateLimiter::Denial ThreeTierRateLimiter::Consume(const TierRateLimit& limit,
                                                          Bucket* bucket,
                                                          std::uint64_t now_ms,
                                                          double cost) {
  Denial denial;
  Refill(limit, bucket, now_ms);
  if (bucket->tokens + 1e-9 >= cost) {
    bucket->tokens = std::max(0.0, bucket->tokens - cost);
    denial.remaining = bucket->tokens;
    return denial;
  }
  denial.limited = true;
  denial.remaining = bucket->tokens;
  denial.retry_after_ms = ToRetryAfterMs(cost - bucket->tokens, limit.rate_per_second);
  return denial;
}

void ThreeTierRateLimiter::EvictIfNeeded() {
  auto evict = [this](auto& table, std::size_t limit) {
    while (limit != 0 && table.size() > limit) {
      auto victim = table.begin();
      for (auto it = table.begin(); it != table.end(); ++it) {
        if (it->second.last_used_ms < victim->second.last_used_ms) victim = it;
      }
      table.erase(victim);
      ++stats_.evicted;
    }
  };
  evict(connections_, options_.max_connection_keys);
  evict(tenants_, options_.max_tenant_keys);
}

RateDecision ThreeTierRateLimiter::Allow(std::string_view connection_key,
                                        std::string_view tenant_key,
                                        std::uint64_t now_ms) {
  // 顺序固定：服务端 → 连接 → 租户；前档被拒不动后档的桶。
  auto server_denial = Consume(options_.server, &server_, now_ms, 1.0);
  if (server_denial.limited) {
    ++stats_.limited_server;
    RateDecision decision;
    decision.allowed = false;
    decision.tier = GuardTier::kServer;
    decision.retry_after_ms = server_denial.retry_after_ms;
    decision.remaining = server_denial.remaining;
    decision.code = wire::ErrorCode::kRateLimited;
    return decision;
  }

  auto connection = connections_.find(connection_key);
  if (!connection_key.empty()) {
    if (connection == connections_.end()) {
      connection = connections_.emplace(std::string(connection_key), Bucket{}).first;
    }
    auto denial = Consume(options_.connection, &connection->second, now_ms, 1.0);
    if (denial.limited) {
      ++stats_.limited_connection;
      RateDecision decision;
      decision.allowed = false;
      decision.tier = GuardTier::kConnection;
      decision.retry_after_ms = denial.retry_after_ms;
      decision.remaining = denial.remaining;
      decision.code = wire::ErrorCode::kRateLimited;
      return decision;
    }
  }

  if (!tenant_key.empty()) {
    auto tenant = tenants_.find(tenant_key);
    if (tenant == tenants_.end()) {
      tenant = tenants_.emplace(std::string(tenant_key), Bucket{}).first;
    }
    auto denial = Consume(options_.tenant, &tenant->second, now_ms, 1.0);
    if (denial.limited) {
      ++stats_.limited_tenant;
      RateDecision decision;
      decision.allowed = false;
      decision.tier = GuardTier::kTenant;
      decision.retry_after_ms = denial.retry_after_ms;
      decision.remaining = denial.remaining;
      decision.code = wire::ErrorCode::kRateLimited;
      return decision;
    }
  }

  EvictIfNeeded();
  ++stats_.allowed;
  RateDecision decision;
  decision.allowed = true;
  decision.tier = GuardTier::kServer;
  decision.code = wire::ErrorCode::kUnspecified;
  return decision;
}

RateDecision ThreeTierRateLimiter::AllowConnection(std::string_view connection_key,
                                                  std::uint64_t now_ms) {
  return Allow(connection_key, {}, now_ms);
}

RateDecision ThreeTierRateLimiter::AllowTenant(std::string_view tenant_key,
                                              std::uint64_t now_ms) {
  return Allow({}, tenant_key, now_ms);
}

RateDecision ThreeTierRateLimiter::AllowServer(std::uint64_t now_ms) {
  return Allow({}, {}, now_ms);
}

void ThreeTierRateLimiter::Reset() {
  server_ = Bucket{};
  connections_.clear();
  tenants_.clear();
}

// ---------------------------------------------------------------------------
// nonce 防重放
// ---------------------------------------------------------------------------

const char* NonceStateName(NonceState state) noexcept {
  switch (state) {
    case NonceState::kFresh:
      return "FRESH";
    case NonceState::kReplay:
      return "REPLAY";
    case NonceState::kExpired:
      return "EXPIRED";
    case NonceState::kInvalid:
      return "INVALID";
  }
  return "UNKNOWN";
}

NonceReplayGuard::NonceReplayGuard(NonceGuardOptions options) : options_(options) {}

NonceDecision NonceReplayGuard::CheckAt(std::string_view nonce, std::uint64_t request_time_ms,
                                        std::uint64_t now_ms) {
  const auto window = static_cast<std::uint64_t>(std::max<std::int64_t>(options_.window.count(), 0));
  const bool skew = request_time_ms > now_ms ? (request_time_ms - now_ms > window)
                                             : (now_ms - request_time_ms > window);
  if (skew) {
    ++stats_.expired;
    NonceDecision decision;
    decision.state = NonceState::kExpired;
    return decision;
  }
  return Check(nonce, now_ms);
}

NonceDecision NonceReplayGuard::Check(std::string_view nonce, std::uint64_t now_ms) {
  NonceDecision decision;
  if (nonce.size() < options_.min_length || nonce.size() > options_.max_length) {
    ++stats_.invalid;
    decision.state = NonceState::kInvalid;
    return decision;
  }

  PurgeExpired(now_ms);

  auto it = entries_.find(nonce);
  if (it != entries_.end()) {
    const std::uint64_t remaining = it->second > now_ms ? it->second - now_ms : 0;
    ++stats_.replays;
    decision.state = NonceState::kReplay;
    decision.expires_at_ms = it->second;
    decision.retry_after_ms =
        static_cast<std::uint32_t>(std::min<std::uint64_t>(remaining, 3600000));
    return decision;
  }

  const auto window = static_cast<std::uint64_t>(std::max<std::int64_t>(options_.window.count(), 0));
  const std::uint64_t expires = now_ms + window;
  entries_.emplace(std::string(nonce), expires);
  while (options_.max_entries != 0 && entries_.size() > options_.max_entries) {
    auto victim = entries_.begin();
    for (auto scan = entries_.begin(); scan != entries_.end(); ++scan) {
      if (scan->second < victim->second) victim = scan;
    }
    entries_.erase(victim);
    ++stats_.purged;
  }
  ++stats_.fresh;
  decision.state = NonceState::kFresh;
  decision.expires_at_ms = expires;
  return decision;
}

std::size_t NonceReplayGuard::PurgeExpired(std::uint64_t now_ms) {
  std::size_t purged = 0;
  for (auto it = entries_.begin(); it != entries_.end();) {
    if (it->second <= now_ms) {
      it = entries_.erase(it);
      ++purged;
      ++stats_.purged;
    } else {
      ++it;
    }
  }
  return purged;
}

void NonceReplayGuard::Reset() { entries_.clear(); }

// ---------------------------------------------------------------------------
// trace_id 贯穿
// ---------------------------------------------------------------------------

TraceContext TraceIds::New(std::uint64_t seed) {
  std::uint64_t state = seed == 0 ? 0x1234567890ABCDEFULL : seed;
  TraceContext trace;
  const std::uint64_t hi = SplitMix64(&state);
  const std::uint64_t lo = SplitMix64(&state);
  trace.trace_id = Hex64(hi, 16) + Hex64(lo, 16);
  trace.span_id = Hex64(SplitMix64(&state), 16);
  trace.flags = 1;
  return trace;
}

std::optional<TraceContext> TraceIds::Parse(std::string_view text) {
  std::string_view trace_part;
  std::string_view span_part;
  std::uint8_t flags = 1;

  if (text.size() >= 55 && text[2] == '-' && text[35] == '-' && text[52] == '-') {
    // W3C traceparent: 00-<32hex>-<16hex>-<2hex>
    trace_part = text.substr(3, 32);
    span_part = text.substr(36, 16);
    const std::string_view flag_part = text.substr(53, 2);
    if (!IsHex(flag_part)) return std::nullopt;
    const auto hex_digit = [](char ch) -> unsigned {
      if (ch >= '0' && ch <= '9') return static_cast<unsigned>(ch - '0');
      if (ch >= 'a' && ch <= 'f') return static_cast<unsigned>(ch - 'a' + 10);
      return static_cast<unsigned>(ch - 'A' + 10);
    };
    flags = static_cast<std::uint8_t>(hex_digit(flag_part[0]) * 16 + hex_digit(flag_part[1]));
  } else {
    const std::size_t slash = text.find('/');
    const std::size_t comma = text.find(',');
    const std::size_t sep = slash != std::string_view::npos ? slash : comma;
    if (sep == std::string_view::npos) return std::nullopt;
    trace_part = text.substr(0, sep);
    span_part = text.substr(sep + 1);
  }

  if (trace_part.size() != 32 || span_part.size() != 16) return std::nullopt;
  if (!IsHex(trace_part) || !IsHex(span_part)) return std::nullopt;

  TraceContext trace;
  trace.trace_id.assign(trace_part.data(), trace_part.size());
  trace.span_id.assign(span_part.data(), span_part.size());
  trace.flags = flags;
  return trace;
}

std::string TraceIds::Format(const TraceContext& trace) {
  if (trace.trace_id.empty() && trace.span_id.empty()) return {};
  std::string text = "trace_id=";
  text += trace.trace_id;
  text += ",span_id=";
  text += trace.span_id;
  return text;
}

std::string TraceIds::ToTraceparent(const TraceContext& trace) {
  if (trace.trace_id.size() != 32 || trace.span_id.size() != 16) return {};
  char flag[4];
  std::snprintf(flag, sizeof(flag), "%02x", static_cast<unsigned>(trace.flags));
  return "00-" + trace.trace_id + "-" + trace.span_id + "-" + flag;
}

TraceContext TraceIds::Ensure(const TraceContext& trace, const TraceContext& fallback) {
  TraceContext merged = trace;
  if (merged.trace_id.empty()) merged.trace_id = fallback.trace_id;
  if (merged.span_id.empty()) merged.span_id = fallback.span_id;
  return merged;
}

// ---------------------------------------------------------------------------
// 日志脱敏
// ---------------------------------------------------------------------------

LogRedactor::LogRedactor(std::string salt) : salt_(std::move(salt)) {}

std::string LogRedactor::Hash(std::string_view value) const {
  // FNV-1a 64，先混盐：脱敏只需稳定 + 不可逆推，不需要密码学强度。
  std::uint64_t hash = 0xCBF29CE484222325ULL;
  for (char ch : salt_) {
    hash ^= static_cast<unsigned char>(ch);
    hash *= 0x100000001B3ULL;
  }
  hash ^= 0x9E3779B97F4A7C15ULL;
  for (char ch : value) {
    hash ^= static_cast<unsigned char>(ch);
    hash *= 0x100000001B3ULL;
  }
  hash ^= hash >> 33;
  hash *= 0xFF51AFD7ED558CCDULL;
  hash ^= hash >> 33;
  return Hex64(hash, 16);
}

std::string LogRedactor::Peer(std::string_view peer_id) const {
  if (peer_id.empty()) return "peer#-";
  return "peer#" + Hash(peer_id);
}

std::string LogRedactor::Session(std::string_view session_id) const {
  if (session_id.empty()) return "sess#-";
  return "sess#" + Hash(session_id);
}

std::string LogRedactor::PacketSummary(const wire::Packet& packet) const {
  std::string text = "type=";
  text += PacketTypeName(static_cast<std::uint32_t>(packet.header.type));
  text += " bytes=";
  text += std::to_string(packet.payload.size());
  if (!packet.header.tenant_id.empty()) {
    text += " tenant=";
    text += packet.header.tenant_id;
  }
  if (!packet.header.trace_id.empty()) {
    text += " trace_id=";
    text += packet.header.trace_id;
  }
  return text;
}

std::string LogRedactor::TenantPacketSummary(const wire::TenantPacket& packet) const {
  std::string text = "tenant=";
  text += packet.header.tenant_id;
  text += " type=";
  text += packet.header.tenant_msg_type;
  text += " seq=";
  text += std::to_string(packet.header.tenant_seq);
  text += " bytes=";
  text += std::to_string(packet.payload.size());
  if (!packet.header.client_msg_id.empty()) {
    text += " msg=";
    text += Hash(packet.header.client_msg_id);
  }
  return text;
}

// ---------------------------------------------------------------------------
// 组合准入流水线
// ---------------------------------------------------------------------------

SignalingGuard::SignalingGuard(GuardOptions options)
    : limiter_(options.rate_limit),
      nonce_(options.nonce),
      idempotency_(std::make_unique<MemoryIdempotencyStore>(options.idempotency)),
      seq_(options.seq),
      redactor_(std::move(options.redaction_salt)) {}

RateDecision SignalingGuard::AdmitConnection(std::string_view connection_key,
                                            std::string_view tenant_key,
                                            std::uint64_t now_ms) {
  return limiter_.Allow(connection_key, tenant_key, now_ms);
}

GuardAdmission SignalingGuard::AdmitRegister(std::string_view connection_key,
                                            std::string_view tenant_key,
                                            std::string_view nonce,
                                            std::uint64_t request_time_ms,
                                            std::uint64_t now_ms) {
  GuardAdmission admission;
  admission.rate = limiter_.Allow(connection_key, tenant_key, now_ms);
  if (!admission.rate.allowed) {
    admission.error.code = static_cast<std::uint32_t>(wire::ErrorCode::kRateLimited);
    admission.error.retryable = true;
    admission.error.retry_after_ms = admission.rate.retry_after_ms;
    admission.error.message = "rate limited";
    return admission;
  }

  admission.nonce_decision = nonce_.CheckAt(nonce, request_time_ms, now_ms);
  if (!admission.nonce_decision.accepted()) {
    admission.error.code = static_cast<std::uint32_t>(wire::ErrorCode::kPeerAuthFailed);
    admission.error.retryable = admission.nonce_decision.state == NonceState::kReplay;
    admission.error.retry_after_ms = admission.nonce_decision.retry_after_ms;
    admission.error.message = admission.nonce_decision.state == NonceState::kReplay
                                  ? "nonce replayed"
                                  : "nonce rejected";
    return admission;
  }

  admission.allowed = true;
  admission.error.code = static_cast<std::uint32_t>(wire::ErrorCode::kUnspecified);
  return admission;
}

TenantGuardOutcome SignalingGuard::OnTenantPacket(std::string_view scope,
                                                  const wire::TenantPacket& packet,
                                                  std::uint64_t now_ms) {
  TenantGuardOutcome outcome;

  // 1) 幂等：同一 client_msg_id 只生效一次。没有 client_msg_id 时跳过幂等层。
  const std::string& msg_id = packet.header.client_msg_id;
  if (!msg_id.empty()) {
    outcome.idempotency = idempotency_->Begin(msg_id, now_ms);
    if (!outcome.idempotency.should_process()) {
      outcome.process = false;
      outcome.duplicate = outcome.idempotency.duplicate();
      if (outcome.duplicate) {
        outcome.error.code = static_cast<std::uint32_t>(wire::ErrorCode::kUnspecified);
      } else {
        outcome.error.code = static_cast<std::uint32_t>(wire::ErrorCode::kServerBusy);
        outcome.error.retryable = true;
        outcome.error.retry_after_ms = outcome.idempotency.retry_after_ms;
      }
      return outcome;
    }
  }

  // 2) 序号窗口：缺口不执行业务，等上层补拉后重放。
  TenantGuardOutcome seq_outcome = ObserveTenantSeq(scope, packet.header.tenant_seq, now_ms);
  outcome.seq = seq_outcome.seq;
  outcome.process = seq_outcome.process;
  outcome.duplicate = seq_outcome.duplicate;
  outcome.gap = seq_outcome.gap;
  outcome.resync_required = seq_outcome.resync_required;
  outcome.error = seq_outcome.error;
  // 序号层判死（重复序号/缺口/resync/非法序号）时释放占位，让客户端能用同一 msg_id 重试。
  if (!outcome.process && !msg_id.empty()) idempotency_->Abort(msg_id);
  return outcome;
}

TenantGuardOutcome SignalingGuard::ObserveTenantSeq(std::string_view scope,
                                                   std::uint64_t tenant_seq,
                                                   std::uint64_t now_ms) {
  TenantGuardOutcome outcome;
  outcome.seq = seq_.Observe(scope, tenant_seq, now_ms);
  switch (outcome.seq.event) {
    case SeqEvent::kInOrder:
      outcome.process = true;
      return outcome;
    case SeqEvent::kDuplicate:
      // 序号重复但幂等键不同（客户端重发时换了 msg_id）：按重复丢弃，不重复生效。
      outcome.process = false;
      outcome.duplicate = true;
      outcome.error.code = static_cast<std::uint32_t>(wire::ErrorCode::kUnspecified);
      return outcome;
    case SeqEvent::kGap:
      outcome.process = false;
      outcome.gap = true;
      outcome.error.code = static_cast<std::uint32_t>(wire::ErrorCode::kUnspecified);
      outcome.error.retryable = true;
      return outcome;
    case SeqEvent::kResyncRequired:
      outcome.process = false;
      outcome.resync_required = true;
      outcome.error.code = static_cast<std::uint32_t>(wire::ErrorCode::kSessionInvalid);
      outcome.error.retryable = false;
      outcome.error.message = "resync required";
      return outcome;
    case SeqEvent::kInvalid:
      outcome.process = false;
      outcome.error.code = static_cast<std::uint32_t>(wire::ErrorCode::kProtocolVersionUnsupported);
      outcome.error.message = "invalid tenant_seq";
      return outcome;
  }
  return outcome;
}

void SignalingGuard::CompleteTenantPacket(std::string_view client_msg_id, std::string result,
                                          std::uint64_t now_ms) {
  if (client_msg_id.empty()) return;
  idempotency_->Commit(client_msg_id, std::move(result), now_ms);
}

void SignalingGuard::FailTenantPacket(std::string_view client_msg_id) {
  if (client_msg_id.empty()) return;
  idempotency_->Abort(client_msg_id);
}

void SignalingGuard::ResyncScope(std::string_view scope, std::uint64_t next_seq) {
  seq_.ResetScope(scope, next_seq);
}

bool SignalingGuard::RequiresResync(std::string_view scope) const {
  return seq_.RequiresResync(scope);
}

}  // namespace signaling
}  // namespace uvpp
