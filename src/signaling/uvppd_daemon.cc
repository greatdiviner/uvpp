// uvpp - uvppd 进程外壳装配实现（PLAN-SIGNALING §14 L9 第一片）。
//
// SPDX-License-Identifier: MIT

#include <uvpp/signaling/uvppd_daemon.h>

#include <uvpp/signaling/tenant_dispatch.h>

#include <uvpp/core/clock.h>
#include <uvpp/core/coro_io.h>
#include <uvpp/version.h>

#include <atomic>
#include <cstdio>

namespace uvpp {
namespace signaling {
namespace {

std::uint64_t NowMillis() { return MonotonicNanos() / 1000000ULL; }

const char* PhaseStatus(AccessPhase phase) {
  switch (phase) {
    case AccessPhase::kRegistered:
      return "starting";
    case AccessPhase::kActive:
      return "ok";
    case AccessPhase::kDraining:
      return "draining";
    case AccessPhase::kEmpty:
    case AccessPhase::kStopped:
      return "stopped";
  }
  return "unknown";
}

std::string GeneratedNodeId(std::uint64_t seed) {
  char buffer[24];
  std::snprintf(buffer, sizeof(buffer), "node-%016llx",
                static_cast<unsigned long long>(seed & 0xFFFFFFFFFFFFFFFFULL));
  return std::string(buffer);
}

}  // namespace

struct UvppdDaemon::Impl {
  std::atomic<std::uint64_t> packets{0};
  std::atomic<std::uint64_t> conn_takeovers{0};
  std::atomic<std::uint64_t> tenant_dispatched{0};
  std::atomic<std::uint64_t> conn_cross_node{0};
  std::atomic<std::uint64_t> kick_publish_failures{0};
  std::atomic<std::uint64_t> kick_received{0};
  std::atomic<std::uint64_t> kick_channel_errors{0};
  std::atomic<std::uint64_t> kick_dial_failures{0};
  std::atomic<std::uint64_t> tenant_duplicate{0};
  std::atomic<std::uint64_t> tenant_rejected{0};
  std::atomic<std::uint64_t> rate_limited{0};
  std::atomic<std::uint64_t> guard_server_limited{0};
  std::atomic<std::uint64_t> guard_tenant_limited{0};
};

UvppdDaemon::UvppdDaemon() : impl_(std::make_shared<Impl>()) {}

UvppdDaemon::~UvppdDaemon() = default;

Result<std::shared_ptr<UvppdDaemon>> UvppdDaemon::Create(
    Loop* loop, UvppdOptions options, std::shared_ptr<AccessPeerAuthenticator> authenticator,
    std::shared_ptr<AccessSessionStore> store) {
  if (loop == nullptr) return Error(UV_EINVAL);

  auto daemon = std::shared_ptr<UvppdDaemon>(new UvppdDaemon());
  daemon->loop_ = loop;
  daemon->options_ = std::move(options);
  if (daemon->options_.node_id.empty()) {
    daemon->options_.node_id = GeneratedNodeId(NowMillis() ^ 0x9E3779B97F4A7C15ULL);
  }

  GuardOptions guard_options;
  guard_options.rate_limit = daemon->options_.rate_limit;
  guard_options.redaction_salt = daemon->options_.redaction_salt;
  daemon->guard_ = std::make_unique<SignalingGuard>(guard_options);
#if UVPP_HAS_REDIS
  daemon->kick_publisher_ = daemon->options_.kick_publisher;
  if (daemon->options_.kick_source != nullptr) {
    // 回调直接打本 daemon：订阅端与 daemon 同寿命，这里用裸指针是安全的（无环、无锁）。
    (void)daemon->AttachKickSource(daemon->options_.kick_source);
  }
  if (daemon->options_.idempotency != nullptr) {
    daemon->tenant_admission_ =
        std::make_shared<SignalingGuardAsync>(*daemon->guard_, daemon->options_.idempotency);
  }
#endif

  AccessSessionOptions session_options;
  session_options.heartbeat_interval = daemon->options_.heartbeat_interval;
  session_options.heartbeat_timeout = daemon->options_.heartbeat_timeout;
  session_options.endpoint_list_version = daemon->options_.endpoint_list_version;
  session_options.endpoints = daemon->options_.endpoints;
  session_options.keys = AccessSessionKeys{};

  auto created_sessions = AccessSessionService::Create(loop, session_options,
                                                       std::move(authenticator), std::move(store));
  if (!created_sessions) return Error(created_sessions.error());
  daemon->sessions_ = *created_sessions;

  AccessOptions access_options;
  access_options.tls_tcp_bind = daemon->options_.tls_tcp_bind;
  access_options.tls = daemon->options_.tls;
  access_options.wss_bind = daemon->options_.wss_bind;
  access_options.wss_path = daemon->options_.wss_path;
  access_options.wss_tls = daemon->options_.wss_tls;
  access_options.max_connections = daemon->options_.max_connections;
  access_options.heartbeat_interval = daemon->options_.heartbeat_interval;
  access_options.heartbeat_timeout = daemon->options_.heartbeat_timeout;
  access_options.shutdown_grace = daemon->options_.shutdown_grace;
  /// 心跳交给会话层：`HeartbeatResponse.server_seq` 与会话统计都由 L3 维护。
  access_options.local_heartbeat = false;
#if UVPP_HAS_REDIS
  if (daemon->options_.conns != nullptr) {
    ConnLeaseOptions lease_options;
    lease_options.node = daemon->options_.node_id;
    lease_options.region = daemon->options_.region;
    std::weak_ptr<UvppdDaemon> lease_weak = daemon;
    lease_options.kick = [lease_weak](std::string_view previous_node,
                                      std::string_view previous_connection_id) {
      auto self = lease_weak.lock();
      if (!self) return;
      self->KickConnection(previous_node, previous_connection_id);
    };
    daemon->lease_ = ConnLease::Create(daemon->options_.conns, std::move(lease_options));
  }
  {
    std::weak_ptr<UvppdDaemon> access_weak = daemon;
    access_options.on_closed = [access_weak](std::uint64_t connection_id) {
      auto self = access_weak.lock();
      if (!self) return;
      self->OnConnectionClosed(connection_id);
    };
  }
#endif

  std::weak_ptr<UvppdDaemon> weak = daemon;
  AccessPacketHandler handler =
      [weak](std::shared_ptr<AccessConnection> connection, wire::Packet packet) -> Task<void> {
    auto self = weak.lock();
    if (!self) co_return;
    co_await self->HandlePacket(std::move(connection), std::move(packet));
  };

  auto created_access = AccessServer::Create(loop, access_options, std::move(handler));
  if (!created_access) return Error(created_access.error());
  daemon->access_ = *created_access;

  daemon->lifecycle_.Reset(NowMillis());
  return daemon;
}

Task<Result<void>> UvppdDaemon::Start() {
  if (started_) co_return Error(UV_EALREADY);
  started_ = true;
  started_ms_ = NowMillis();
  (void)lifecycle_.Activate(started_ms_);
  if (options_.install_signals) {
    auto installed = InstallSignalHandlers();
    if (!installed) co_return Error(installed.error());
  }
  (void)Spawn(loop_, ServeUntilStopped());
  co_return Result<void>{};
}

Task<void> UvppdDaemon::ServeUntilStopped() {
  auto served = co_await access_->Serve();
  (void)served;
  co_return;
}

Result<void> UvppdDaemon::InstallSignalHandlers() {
  if (signals_.armed()) return Result<void>{};
  std::weak_ptr<UvppdDaemon> weak = shared_from_this();
  auto installed = InstallShutdownSignals(
      loop_,
      [weak](int) {
        auto self = weak.lock();
        if (!self) return;
        if (self->stopping_) return;
        (void)Spawn(self->loop_, self->Stop("sigterm"));
      },
      options_.include_sigint);
  if (!installed) return Error(installed.error());
  signals_ = *installed;
  return Result<void>{};
}

Task<Result<AccessDrainReport>> UvppdDaemon::Stop(std::string reason) {
  if (stopping_) co_return Error(UV_EALREADY);
  stopping_ = true;

  AccessDrainOptions drain = options_.drain;
  drain.reason = std::move(reason);
  drain.stop_after_empty = true;

  auto drained = co_await AccessDrainer::Drain(*access_, lifecycle_, drain);
  signals_.Stop();
  if (!drained) co_return Error(drained.error());

  auto shutdown = co_await access_->Shutdown(options_.shutdown_grace);
  if (!shutdown) co_return Error(shutdown.error());

  co_return *drained;
}

Task<Result<void>> UvppdDaemon::AcceptStream(wire::TransportType transport,
                                             std::shared_ptr<Stream> stream) {
  co_return co_await access_->AcceptStream(transport, std::move(stream));
}

Task<void> UvppdDaemon::HandlePacket(std::shared_ptr<AccessConnection> connection,
                                     wire::Packet packet) {
  impl_->packets.fetch_add(1, std::memory_order_relaxed);

  const std::uint64_t now_ms = NowMillis();
  if (packet.header.trace_id.empty()) {
    packet.header.trace_id =
        TraceIds::New(now_ms ^ (connection != nullptr ? connection->id() : 0)).trace_id;
  }

  std::string connection_key = "c";
  if (connection != nullptr) connection_key += std::to_string(connection->id());

  auto decision = guard_->AdmitConnection(connection_key, packet.header.tenant_id, now_ms);
  if (!decision.allowed) {
    impl_->rate_limited.fetch_add(1, std::memory_order_relaxed);
    if (decision.tier == GuardTier::kServer) {
      impl_->guard_server_limited.fetch_add(1, std::memory_order_relaxed);
    } else if (decision.tier == GuardTier::kTenant) {
      impl_->guard_tenant_limited.fetch_add(1, std::memory_order_relaxed);
    }
    if (connection == nullptr) co_return;

    wire::Error error;
    error.code = static_cast<std::uint32_t>(wire::ErrorCode::kRateLimited);
    error.message = "rate limited";
    error.retryable = true;
    error.retry_after_ms = decision.retry_after_ms;
    auto payload = wire::EncodeError(error);
    if (!payload) co_return;

    wire::Packet reply;
    reply.header.version = wire::kProtocolVersion;
    reply.header.type = wire::PacketType::kError;
    reply.header.packet_id = 0;
    reply.header.request_id = packet.header.request_id;
    reply.header.trace_id = packet.header.trace_id;
    reply.header.payload_encoding = wire::kPayloadProtobuf;
    reply.payload = *payload;
    (void)connection->SendPacket(reply, /*droppable=*/true);
    co_return;
  }

  if (packet.header.type == wire::PacketType::kTenantMessage) {
    co_await DispatchTenantPacket(std::move(connection), std::move(packet));
    co_return;
  }

  auto session = connection;
  const wire::PacketType type = packet.header.type;
  co_await sessions_->Handle(std::move(connection), std::move(packet));
#if UVPP_HAS_REDIS
  co_await AfterSessionPacket(std::move(session), type);
#else
  (void)session;
  (void)type;
#endif
}

namespace {

/// 直接把 `wire::Error` 作为 `kError` 帧发出去（租户路径的回包形态）。
void SendErrorReply(const std::shared_ptr<AccessConnection>& connection, const wire::Packet& request,
                    wire::Error error) {
  if (connection == nullptr) return;
  error.request_id = request.header.request_id;
  auto payload = wire::EncodeError(error);
  if (!payload) return;

  wire::Packet reply;
  reply.header.version = wire::kProtocolVersion;
  reply.header.type = wire::PacketType::kError;
  reply.header.packet_id = 0;
  reply.header.request_id = request.header.request_id;
  reply.header.trace_id = request.header.trace_id;
  reply.header.payload_encoding = wire::kPayloadProtobuf;
  reply.payload = std::move(*payload);
  (void)connection->SendPacket(reply, /*droppable=*/true);
}

wire::Error TenantRetryableError(std::string message) {
  wire::Error error;
  error.code = static_cast<std::uint32_t>(wire::ErrorCode::kUnspecified);
  error.message = std::move(message);
  error.retryable = true;
  return error;
}

}  // namespace

Task<void> UvppdDaemon::DispatchTenantPacket(std::shared_ptr<AccessConnection> connection,
                                             wire::Packet packet) {
  auto decoded = DecodeTenantRequest(packet);
  if (!decoded) {
    impl_->tenant_rejected.fetch_add(1, std::memory_order_relaxed);
    SendErrorReply(connection, packet, TenantRetryableError("malformed tenant packet"));
    co_return;
  }

  const wire::TenantPacket& tenant = *decoded;
  // 序号窗口与幂等键的 scope：租户 + 对端（未注册时退化成连接号），避免不同 peer 的序号
  // 互相推高窗口——`tenant_seq` 是 per-peer 单调序号。
  std::string scope = tenant.header.tenant_id;
  scope += '|';
  if (connection != nullptr && !connection->peer_id().empty()) {
    scope += connection->peer_id();
  } else {
    scope += "c";
    scope += std::to_string(connection != nullptr ? connection->id() : 0);
  }

  const std::uint64_t now_ms = NowMillis();
  TenantGuardOutcome outcome;
#if UVPP_HAS_REDIS
  if (tenant_admission_ != nullptr) {
    auto admitted = co_await tenant_admission_->OnTenantPacket(scope, tenant, now_ms);
    if (!admitted) {
      // fail-closed：幂等存储不可用时不放行（否则重复投递会打穿业务），让客户端重试。
      impl_->tenant_rejected.fetch_add(1, std::memory_order_relaxed);
      SendErrorReply(connection, packet, TenantRetryableError("idempotency store unavailable"));
      co_return;
    }
    outcome = std::move(*admitted);
  } else
#endif
  {
    outcome = guard_->OnTenantPacket(scope, tenant, now_ms);
  }

  if (!outcome.process) {
    if (outcome.duplicate) {
      impl_->tenant_duplicate.fetch_add(1, std::memory_order_relaxed);
      auto reply = BuildTenantReply(packet, outcome, outcome.idempotency.result);
      if (reply && connection != nullptr) (void)connection->SendPacket(*reply, true);
      co_return;
    }
    impl_->tenant_rejected.fetch_add(1, std::memory_order_relaxed);
    auto reply = BuildTenantReply(packet, outcome, std::string_view{});
    if (reply && connection != nullptr) (void)connection->SendPacket(*reply, true);
    co_return;
  }

  if (!options_.on_tenant_message) {
    // 没有业务处理点：占位要立刻释放（否则 30 s 内同一 client_msg_id 全被当成 in-flight），
    // 并回可重试错误——不静默丢包。
#if UVPP_HAS_REDIS
    if (tenant_admission_ != nullptr) {
      (void)co_await tenant_admission_->FailTenantPacket(tenant.header.client_msg_id);
    } else {
      guard_->FailTenantPacket(tenant.header.client_msg_id);
    }
#else
    guard_->FailTenantPacket(tenant.header.client_msg_id);
#endif
    impl_->tenant_rejected.fetch_add(1, std::memory_order_relaxed);
    SendErrorReply(connection, packet, TenantRetryableError("tenant message not handled here"));
    co_return;
  }

  auto handled = co_await options_.on_tenant_message(connection, tenant);
  if (!handled) {
#if UVPP_HAS_REDIS
    if (tenant_admission_ != nullptr) {
      (void)co_await tenant_admission_->FailTenantPacket(tenant.header.client_msg_id);
    } else {
      guard_->FailTenantPacket(tenant.header.client_msg_id);
    }
#else
    guard_->FailTenantPacket(tenant.header.client_msg_id);
#endif
    impl_->tenant_rejected.fetch_add(1, std::memory_order_relaxed);
    SendErrorReply(connection, packet, TenantRetryableError("tenant handler failed"));
    co_return;
  }

#if UVPP_HAS_REDIS
  if (tenant_admission_ != nullptr) {
    auto committed = co_await tenant_admission_->CompleteTenantPacket(
        tenant.header.client_msg_id, *handled, NowMillis());
    if (!committed) {
      // 业务已经跑完，只是幂等结果没落盘：仍回 ACK（客户端不必重放），但记一次拒绝指标。
      impl_->tenant_rejected.fetch_add(1, std::memory_order_relaxed);
    }
  } else {
    guard_->CompleteTenantPacket(tenant.header.client_msg_id, *handled, NowMillis());
  }
#else
  guard_->CompleteTenantPacket(tenant.header.client_msg_id, *handled, NowMillis());
#endif

  impl_->tenant_dispatched.fetch_add(1, std::memory_order_relaxed);
  auto reply = BuildTenantReply(packet, outcome, *handled);
  if (reply && connection != nullptr) (void)connection->SendPacket(*reply, true);
  co_return;
}

#if UVPP_HAS_REDIS
namespace {

std::string ConnectionKey(std::uint64_t connection_id) {
  return std::string("c") + std::to_string(connection_id);
}

std::string TransportName(wire::TransportType transport) {
  switch (transport) {
    case wire::TransportType::kTlsTcp:
      return "tls";
    case wire::TransportType::kWss:
      return "wss";
    case wire::TransportType::kQuic:
      return "quic";
    default:
      return "unknown";
  }
}

/// `"c<digits>"` → connection_id；形状不对返回 0（0 不是合法连接号）。
std::uint64_t ParseConnectionKey(std::string_view key) {
  if (key.size() < 2 || key[0] != 'c') return 0;
  std::uint64_t value = 0;
  for (std::size_t i = 1; i < key.size(); ++i) {
    if (key[i] < '0' || key[i] > '9') return 0;
    value = value * 10 + static_cast<std::uint64_t>(key[i] - '0');
  }
  return value;
}

}  // namespace

Result<void> UvppdDaemon::AttachKickSource(
    std::shared_ptr<store::redis::Subscriber> subscriber) {
  if (subscriber == nullptr) return Error(UV_EINVAL);
  if (kick_requested_ || kick_subscriber_ != nullptr) return Error(UV_EALREADY);
  kick_requested_ = true;
  UvppdDaemon* raw = this;
  auto subscribed = KickSubscriber::Create(
      std::move(subscriber), [raw](const KickNotice& notice) {
        if (!notice.node_id.empty() && notice.node_id != raw->options_.node_id) return;
        raw->impl_->kick_received.fetch_add(1, std::memory_order_relaxed);
        raw->KickLocalConnection(notice.connection_id);
      });
  if (!subscribed) return Error(subscribed.error());
  kick_subscriber_ = *subscribed;
  (void)Spawn(loop_, ServeKickChannel());
  return Result<void>{};
}

Task<void> UvppdDaemon::PublishKick(KickNotice notice) {
  if (kick_publisher_ == nullptr) co_return;
  auto published = co_await kick_publisher_->Publish(notice);
  if (!published) impl_->kick_publish_failures.fetch_add(1, std::memory_order_relaxed);
  co_return;
}

Result<void> UvppdDaemon::AttachKickChannel(std::string endpoint,
                                             store::redis::Connection::Options connection_options,
                                             store::redis::Connection::DialOptions dial_options,
                                             KickReconnectOptions policy) {
  if (endpoint.empty()) return Error(UV_EINVAL);
  const Endpoint parsed = Endpoint::FromString(endpoint.c_str());
  if (!parsed.valid()) return Error(UV_EINVAL);
  if (kick_requested_ || kick_subscriber_ != nullptr) return Error(UV_EALREADY);
  kick_requested_ = true;
  kick_endpoint_ = std::move(endpoint);
  kick_conn_options_ = std::move(connection_options);
  kick_dial_options_ = std::move(dial_options);
  kick_policy_ = policy;
  (void)Spawn(loop_, ServeKickChannel());
  return Result<void>{};
}

Task<void> UvppdDaemon::ServeKickChannel() {
  // 首次 Dial 也走重试：Redis 比 uvppd 晚起来是常态，一次失败就永久没有踢线通道不合理。
  // 连上之后交给 `RunForever()` 自愈；它只在"策略放弃"或"取消"时返回，那时整条重来。
  std::uint32_t attempt = 0;
  for (;;) {
    // 具名局部量：GCC 11.4 的协程帧不接受临时的聚合参数（同 `DirectDialer::Open`）。
    Endpoint endpoint = Endpoint::FromString(kick_endpoint_.c_str());
    store::redis::Connection::Options conn_options = kick_conn_options_;
    store::redis::Connection::DialOptions dial_options = kick_dial_options_;
    auto connection = co_await store::redis::Connection::Dial(loop_, endpoint,
                                                              std::move(conn_options), dial_options);
    if (!connection) {
      impl_->kick_dial_failures.fetch_add(1, std::memory_order_relaxed);
      if (kick_policy_.max_attempts != 0 && attempt + 1 >= kick_policy_.max_attempts) co_return;
      co_await SleepFor(KickReconnectDelay(attempt, kick_policy_));
      ++attempt;
      continue;
    }
    auto subscriber = co_await store::redis::Subscriber::Create(*connection);
    if (!subscriber) {
      impl_->kick_dial_failures.fetch_add(1, std::memory_order_relaxed);
      if (kick_policy_.max_attempts != 0 && attempt + 1 >= kick_policy_.max_attempts) co_return;
      co_await SleepFor(KickReconnectDelay(attempt, kick_policy_));
      ++attempt;
      continue;
    }
    UvppdDaemon* raw = this;
    auto kick = KickSubscriber::Create(*subscriber, [raw](const KickNotice& notice) {
      if (!notice.node_id.empty() && notice.node_id != raw->options_.node_id) return;
      raw->impl_->kick_received.fetch_add(1, std::memory_order_relaxed);
      raw->KickLocalConnection(notice.connection_id);
    });
    if (!kick) co_return;
    kick_subscriber_ = *kick;
    auto dialer = [this]() -> Task<Result<std::shared_ptr<store::redis::Connection>>> {
      Endpoint replacement = Endpoint::FromString(kick_endpoint_.c_str());
      store::redis::Connection::Options options = kick_conn_options_;
      store::redis::Connection::DialOptions dial = kick_dial_options_;
      co_return co_await store::redis::Connection::Dial(loop_, replacement, std::move(options), dial);
    };
    auto ran = co_await (*kick)->RunForever(dialer, kick_policy_);
    if (!ran && ran.error() != UV_ECANCELED) {
      impl_->kick_channel_errors.fetch_add(1, std::memory_order_relaxed);
    }
    kick_subscriber_.reset();
    if (ran && ran.error() == UV_ECANCELED) co_return;
    if (kick_policy_.max_attempts != 0 && attempt + 1 >= kick_policy_.max_attempts) co_return;
    co_await SleepFor(KickReconnectDelay(attempt, kick_policy_));
    ++attempt;
  }
}

Task<void> UvppdDaemon::AfterSessionPacket(std::shared_ptr<AccessConnection> connection,
                                           wire::PacketType type) {
  if (lease_ == nullptr || connection == nullptr) co_return;
  const auto state = sessions_->Connection(connection->id());
  if (!state.has_value() || !state->registered || state->peer_id.empty()) co_return;

  const std::string key = ConnectionKey(connection->id());
  const std::int64_t now_ms = static_cast<std::int64_t>(NowMillis());
  const auto it = leased_peer_.find(connection->id());
  if (it == leased_peer_.end()) {
    auto claimed = co_await lease_->OnRegistered(state->peer_id, key, state->session_id,
                                                 TransportName(connection->transport()), now_ms);
    if (claimed) {
      leased_peer_.emplace(connection->id(), state->peer_id);
    }
  } else if (type == wire::PacketType::kHeartbeatRequest) {
    (void)co_await lease_->OnHeartbeat(it->second, key, now_ms);
  }
  co_return;
}

void UvppdDaemon::OnConnectionClosed(std::uint64_t connection_id) {
  if (lease_ == nullptr) return;
  const auto it = leased_peer_.find(connection_id);
  if (it == leased_peer_.end()) return;
  std::string peer_id = it->second;
  leased_peer_.erase(it);
  auto lease = lease_;
  const std::string key = ConnectionKey(connection_id);
  (void)Spawn(loop_, [](std::shared_ptr<ConnLease> lease, std::string peer_id,
                        std::string key) -> Task<void> {
    (void)co_await lease->OnClosed(peer_id, key);
    co_return;
  }(std::move(lease), std::move(peer_id), std::move(key)));
}

void UvppdDaemon::KickConnection(std::string_view previous_node,
                                 std::string_view previous_connection_id) {
  if (!previous_node.empty() && previous_node != options_.node_id) {
    // 前主在别的节点：本地连接表里不会有它。有发布端就发一条 `sig:kick` 让那个节点自己踢。
    impl_->conn_cross_node.fetch_add(1, std::memory_order_relaxed);
    if (kick_publisher_ == nullptr || previous_connection_id.empty()) return;
    KickNotice notice;
    notice.node_id = std::string(previous_node);
    notice.connection_id = std::string(previous_connection_id);
    notice.reason = "takeover";
    (void)Spawn(loop_, PublishKick(std::move(notice)));
    return;
  }
  KickLocalConnection(previous_connection_id);
}

void UvppdDaemon::KickLocalConnection(std::string_view connection_key) {
  const std::uint64_t id = ParseConnectionKey(connection_key);
  if (id == 0) return;
  auto old = access_->connections().Find(id);
  if (old == nullptr) return;

  wire::KickNotify notify;
  notify.reason = "takeover";
  notify.message = "another connection registered for this peer";
  auto payload = wire::EncodeKickNotify(notify);
  if (!payload) return;
  wire::Packet packet;
  packet.header.version = wire::kProtocolVersion;
  packet.header.type = wire::PacketType::kKickNotify;
  packet.header.packet_id = 0;
  packet.header.payload_encoding = wire::kPayloadProtobuf;
  packet.payload = *payload;
  (void)old->SendPacket(packet);
  // 先把 KickNotify 写出去再关，客户端才看得到原因而不是一个裸 RST。
  old->CloseAfterFlush();
  impl_->conn_takeovers.fetch_add(1, std::memory_order_relaxed);
}
#endif

UvppdHealth UvppdDaemon::health() const {
  UvppdHealth health;
  health.phase = lifecycle_.phase();
  health.status = PhaseStatus(health.phase);
  health.serving = access_ != nullptr && access_->serving();
  const auto stats = access_ != nullptr ? access_->stats() : AccessStats{};
  health.connections = static_cast<std::size_t>(stats.active);
  health.uptime_ms = started_ms_ == 0 ? 0 : NowMillis() - started_ms_;
  health.node_id = options_.node_id;
  health.version = UVPP_VERSION_STRING;
  return health;
}

std::string UvppdDaemon::MetricsText() const {
  const auto access_stats = access_ != nullptr ? access_->stats() : AccessStats{};
  const auto session_stats = sessions_ != nullptr ? sessions_->stats() : AccessSessionStats{};
  const auto rate_stats = guard_ != nullptr ? guard_->rate_limiter().stats() : RateLimitStats{};

  std::string text;
  text += "# HELP uvppd_up 1 while the process is running (draining still counts as up)\n";
  text += "# TYPE uvppd_up gauge\n";
  text += "uvppd_up 1\n";
  text += "# HELP uvppd_access_phase_info Access lifecycle phase\n";
  text += "# TYPE uvppd_access_phase_info gauge\n";
  text += "uvppd_access_phase_info{phase=\"";
  text += std::string(AccessPhaseName(lifecycle_.phase()));
  text += "\",node=\"";
  text += options_.node_id;
  text += "\"} 1\n";

  char line[256];
  auto gauge = [&](const char* name, const char* help, double value) {
    text += "# HELP ";
    text += name;
    text += " ";
    text += help;
    text += "\n# TYPE ";
    text += name;
    text += " gauge\n";
    std::snprintf(line, sizeof(line), "%s %g\n", name, value);
    text += line;
  };
  auto counter = [&](const char* name, const char* help, double value) {
    text += "# HELP ";
    text += name;
    text += " ";
    text += help;
    text += "\n# TYPE ";
    text += name;
    text += " counter\n";
    std::snprintf(line, sizeof(line), "%s %g\n", name, value);
    text += line;
  };

  gauge("uvppd_connections_active", "open Access connections", static_cast<double>(access_stats.active));
  gauge("uvppd_connections_accepted", "accepted Access connections", static_cast<double>(access_stats.accepted));
  gauge("uvppd_uptime_ms", "process uptime in milliseconds",
        static_cast<double>(started_ms_ == 0 ? 0 : NowMillis() - started_ms_));
  counter("uvppd_frames_in", "inbound frames", static_cast<double>(access_stats.frames_in));
  counter("uvppd_frames_out", "outbound frames", static_cast<double>(access_stats.frames_out));
  counter("uvppd_bytes_in", "inbound bytes", static_cast<double>(access_stats.bytes_in));
  counter("uvppd_bytes_out", "outbound bytes", static_cast<double>(access_stats.bytes_out));
  counter("uvppd_packets", "packets handed to the session layer",
          static_cast<double>(impl_->packets.load(std::memory_order_relaxed)));
  counter("uvppd_tenant_dispatched", "tenant frames handed to the application handler",
          static_cast<double>(impl_->tenant_dispatched.load(std::memory_order_relaxed)));
  counter("uvppd_tenant_duplicate", "tenant frames answered by idempotent replay",
          static_cast<double>(impl_->tenant_duplicate.load(std::memory_order_relaxed)));
  counter("uvppd_tenant_rejected", "tenant frames rejected before/without business handling",
          static_cast<double>(impl_->tenant_rejected.load(std::memory_order_relaxed)));
  counter("uvppd_rate_limited", "frames rejected by the guard",
          static_cast<double>(impl_->rate_limited.load(std::memory_order_relaxed)));
  counter("uvppd_guard_limited_server", "server-tier rate limit hits",
          static_cast<double>(impl_->guard_server_limited.load(std::memory_order_relaxed)));
  counter("uvppd_guard_limited_tenant", "tenant-tier rate limit hits",
          static_cast<double>(impl_->guard_tenant_limited.load(std::memory_order_relaxed)));
  counter("uvppd_guard_allowed", "frames allowed by the guard",
          static_cast<double>(rate_stats.allowed));
  counter("uvppd_register_total", "successful Register frames",
          static_cast<double>(session_stats.registers));
  counter("uvppd_handshake_total", "successful Handshake frames",
          static_cast<double>(session_stats.handshakes));
  counter("uvppd_heartbeat_total", "Handled Heartbeat frames",
          static_cast<double>(session_stats.heartbeats));
#if UVPP_HAS_REDIS
  if (lease_ != nullptr) {
    const auto& lease_stats = lease_->stats();
    counter("uvppd_conn_claims", "sig:conn claims (registrations recorded)", 
            static_cast<double>(lease_stats.claims));
    counter("uvppd_conn_takeovers", "sig:conn takeovers (and local KickNotify sent)",
            static_cast<double>(impl_->conn_takeovers.load(std::memory_order_relaxed)));
    counter("uvppd_conn_touch_misses", "heartbeats that found the route already taken over",
            static_cast<double>(lease_stats.touch_misses));
    counter("uvppd_conn_release_skipped", "disconnects that left a newer route in place",
            static_cast<double>(lease_stats.release_skipped));
    counter("uvppd_conn_cross_node_takeovers", "takeovers whose previous owner sits on another node",
            static_cast<double>(impl_->conn_cross_node.load(std::memory_order_relaxed)));
    counter("uvppd_kick_published_failures", "sig:kick publishes that failed",
            static_cast<double>(impl_->kick_publish_failures.load(std::memory_order_relaxed)));
    counter("uvppd_kick_received", "sig:kick notices that targeted this node",
            static_cast<double>(impl_->kick_received.load(std::memory_order_relaxed)));
    counter("uvppd_kick_channel_errors", "sig:kick subscription rounds that ended in an error",
            static_cast<double>(impl_->kick_channel_errors.load(std::memory_order_relaxed)));
    std::uint64_t dial_failures =
        impl_->kick_dial_failures.load(std::memory_order_relaxed);
    std::uint64_t reconnects = 0;
    std::uint64_t dropped = 0;
    if (kick_subscriber_ != nullptr) {
      dial_failures += kick_subscriber_->dial_failures();
      reconnects = kick_subscriber_->reconnects();
      dropped = kick_subscriber_->dropped();
    }
    counter("uvppd_kick_dial_failures", "sig:kick dial/re-attach attempts that failed",
            static_cast<double>(dial_failures));
    counter("uvppd_kick_reconnects", "sig:kick connections successfully replaced after a drop",
            static_cast<double>(reconnects));
    counter("uvppd_kick_dropped", "sig:kick frames dropped because they did not decode",
            static_cast<double>(dropped));
  }
#endif
  return text;
}

}  // namespace signaling
}  // namespace uvpp
