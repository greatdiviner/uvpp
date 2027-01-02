// uvpp - uvppd 进程外壳装配实现（PLAN-SIGNALING §14 L9 第一片）。
//
// SPDX-License-Identifier: MIT

#include <uvpp/signaling/uvppd_daemon.h>

#include <uvpp/platform/os.h>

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

/// 断开收尾队列上限：连接表本身受 `max_connections` 约束，这里只是防止目录/路由长时间
/// 不可用时无界增长；超了丢最老的（那些 peer 的连接早就没了，残留靠 TTL / 下次 join 覆盖）。
constexpr std::size_t kMaxPendingPeerDetach = 65536;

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
  std::atomic<std::uint64_t> room_joins{0};
  std::atomic<std::uint64_t> room_leaves{0};
  std::atomic<std::uint64_t> room_announces{0};
  std::atomic<std::uint64_t> room_fanout_delivered{0};
  std::atomic<std::uint64_t> room_fanout_dropped{0};
  std::atomic<std::uint64_t> room_fanout_offline{0};
  std::atomic<std::uint64_t> room_fanout_over_cap{0};
  /// 上一次排空结束时仍指向本节点的路由条数（`sig:route` 对账口径）。
  std::atomic<std::size_t> drain_stale_routes{0};
  /// 排空期路由对账报错的次数（保守保持 DRAINING，不让"对不上"被当成"干净"）。
  std::atomic<std::uint64_t> drain_route_errors{0};
  /// 排空期被拒的新连接条数（`Stop()` 已开始之后才接上来的流）。
  std::atomic<std::uint64_t> rejected_draining{0};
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

  if (daemon->options_.push_route_writer != nullptr) {
    SessionRouteOptions route_options;
    route_options.node_id = daemon->options_.node_id;
    route_options.ttl = daemon->options_.route_ttl;
    route_options.refresh = daemon->options_.route_refresh;
    auto keeper = SessionRouteKeeper::Create(daemon->options_.push_route_writer, route_options);
    if (keeper == nullptr) {
      // `ttl <= refresh` 会让键先过期再续期——那是"路由随机消失"的配置，直接拒。
      return Error(UV_EINVAL);
    }
    daemon->session_route_ = std::move(keeper);
  }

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
    // 「认领 + 写路由」合成一条 EVAL：路由键前缀只能从 Redis 写侧拿（`PushDeliveryKeys`
    // 是它的单一来源），内存写侧没有跨节点一致性可言，也就没有合并的必要。
    if (daemon->session_route_ != nullptr) {
      if (auto redis_writer =
              std::dynamic_pointer_cast<RedisPushRouteWriter>(daemon->session_route_->writer());
          redis_writer != nullptr) {
        lease_options.route_key_prefix = redis_writer->keys().Route("");
        lease_options.route_ttl = daemon->options_.route_ttl;
      }
    }
    daemon->lease_ = ConnLease::Create(daemon->options_.conns, std::move(lease_options));
  }
#endif

  {
    std::weak_ptr<UvppdDaemon> access_weak = daemon;
    access_options.on_closed = [access_weak](std::uint64_t connection_id) {
      auto self = access_weak.lock();
      if (!self) return;
      self->OnAccessClosed(connection_id);
    };
  }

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

  if (daemon->options_.enable_rooms) {
    // 房间服务拿的是 `connections()` 的地址：连接表与 AccessServer 同寿命，指针稳定。
    auto rooms = RoomService::Create(&daemon->access_->connections(), daemon->options_.room_options);
    if (!rooms) return Error(rooms.error());
    daemon->rooms_ = std::move(*rooms);
  }

  if (daemon->options_.remote_rooms.has_value()) {
    const UvppdRemoteRooms& remote = *daemon->options_.remote_rooms;
    if (daemon->options_.enable_rooms) {
      // 两个真相：本地成员表与目录会各说各话。要跨节点就关掉 `--rooms`。
      return Error(UV_EINVAL);
    }
    if (remote.bus == nullptr || remote.routes == nullptr || remote.directory == nullptr) {
      return Error(UV_EINVAL);
    }
    daemon->local_push_ = std::make_unique<LocalPushDispatcher>(&daemon->access_->connections());
    auto transport = ClusterBusPushTransport::Create(remote.bus, remote.transport);
    if (!transport) return Error(transport.error());
    daemon->push_transport_ = *transport;
    auto push = PushCoordinator::Create(remote.push, remote.routes, remote.directory,
                                       daemon->push_transport_, remote.fallback);
    if (!push) return Error(push.error());
    daemon->push_ = *push;
    auto rooms = RoomRemote::Create(remote.directory, daemon->push_, remote.room);
    if (!rooms) return Error(rooms.error());
    daemon->room_remote_ = *rooms;
    auto inbox = PushNodeInbox::Create(remote.bus, daemon->options_.node_id,
                                      daemon->local_push_.get());
    if (!inbox) return Error(inbox.error());
    daemon->push_inbox_ = *inbox;
  }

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
  // 收件箱要在监听起来之前订阅好：第一帧扇出到达时 dispatcher 必须已经在。
  if (push_inbox_ != nullptr) push_inbox_->Start();
  if (room_remote_ != nullptr || session_route_ != nullptr) {
    (void)Spawn(loop_, ServeDeferred(shared_from_this()));
  }
  (void)Spawn(loop_, ServeUntilStopped());
  co_return Result<void>{};
}

Task<void> UvppdDaemon::SignalShutdown() {
  auto stopped = co_await Stop("sigterm");
  (void)stopped;  // 失败也要停：继续 Run() 只会把进程挂在这里等 SIGKILL。
  if (stop_loop_after_drain_ && loop_ != nullptr) loop_->Stop();
  co_return;
}

Task<void> UvppdDaemon::ServeUntilStopped() {
  auto served = co_await access_->Serve();
  (void)served;
  co_return;
}

Result<void> UvppdDaemon::InstallSignalHandlers(bool stop_loop_after_drain) {
  if (signals_.armed()) return Result<void>{};
  stop_loop_after_drain_ = stop_loop_after_drain;
  // SIGPIPE 必须先忽略。信令服务每天都在写"对端已经走掉"的 socket（客户端放弃握手、
  // 浏览器关标签页、代理掉线），POSIX 默认处置是把整个进程杀掉——安静到连一行日志都没有。
  if (int pipe = IgnoreSigPipe(); pipe != 0) return Error(pipe);
  std::weak_ptr<UvppdDaemon> weak = shared_from_this();
  auto installed = InstallShutdownSignals(
      loop_,
      [weak](int) {
        auto self = weak.lock();
        if (!self) return;
        if (self->stopping_) return;
        (void)Spawn(self->loop_, self->SignalShutdown());
      },
      options_.include_sigint);
  if (!installed) return Error(installed.error());
  signals_ = *installed;
  return Result<void>{};
}

Task<Result<AccessDrainReport>> UvppdDaemon::Stop(std::string reason) {
  if (stopping_) co_return Error(UV_EALREADY);
  stopping_ = true;
  if (options_.on_drain_start) options_.on_drain_start();

  // 排空期不再接受新的下行推送：`LocalPushDispatcher` 关闸，已经进队列的帧照常写完。
  if (local_push_ != nullptr) local_push_->SetDraining(true);

  AccessDrainOptions drain = options_.drain;
  drain.reason = std::move(reason);
  drain.stop_after_empty = true;
  // 排空条件里的"仍指向本节点的路由条数"接上 `sig:route` 写侧的真实在线集合：
  // 连接关掉 → 收尾协程按 owner 删键 → `live()` 归零，排空才算真的干净。
  // 不接的话排空只看连接表，键可能比连接多活一个 TTL（滚动升级时对端会往死地址扇出）。
  if (session_route_ != nullptr && !drain.route_reconciler) {
    std::shared_ptr<SessionRouteKeeper> keeper = session_route_;
    drain.route_reconciler = [keeper]() -> Result<std::size_t> { return keeper->live(); };
  }

  auto drained = co_await AccessDrainer::Drain(*access_, lifecycle_, drain);
  signals_.Stop();
  if (push_inbox_ != nullptr) push_inbox_->Stop();
  if (!drained) co_return Error(drained.error());
  impl_->drain_stale_routes.store(drained->remaining.stale_routes, std::memory_order_relaxed);
  impl_->drain_route_errors.fetch_add(drained->route_reconcile_errors,
                                      std::memory_order_relaxed);

  auto shutdown = co_await access_->Shutdown(options_.shutdown_grace);
  if (!shutdown) co_return Error(shutdown.error());

  // 关连接会在 `on_closed` 里把退房条目塞进队列；这里等它们真的写进目录（有界等待），
  // 否则进程退出时目录里会留下"已经不在线的成员"。
  if (room_remote_ != nullptr || session_route_ != nullptr) {
    peer_detach_closed_ = true;
    const auto deadline = std::chrono::steady_clock::now() + options_.shutdown_grace;
    while (!peer_detach_.empty() && std::chrono::steady_clock::now() < deadline) {
      co_await SleepFor(std::chrono::milliseconds(1));
    }
    // 兜底：队列排空但路由表里可能还有本节点写下的键（例如 peer 被新连接接管后旧连接
    // 的断开事件被跳过）。停服时按 owner 全删一次，让排空对账与 `sig:route` 一致。
    if (session_route_ != nullptr) {
      co_await session_route_->RetractAll();
    }
  }

  co_return *drained;
}

Task<Result<void>> UvppdDaemon::AcceptStream(wire::TransportType transport,
                                             std::shared_ptr<Stream> stream) {
  if (stopping_) {
    // 排空期不再接新连接：见头文件里 `AcceptStream` 的说明（收了会把 `sig:route`
    // 写回去，`Drain` 的 `live()==0` 条件就永远不成立）。
    impl_->rejected_draining.fetch_add(1, std::memory_order_relaxed);
    if (stream != nullptr) stream->Close();
    co_return Error(UV_ECANCELED);
  }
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
  if (connection != nullptr && !connection->peer_id().empty()) {
    // 房间退房发生在 `on_closed`（那时连接已从表里移除，只剩 connection_id），
    // 所以 peer 身份必须在还看得到连接的时候记下来。租户同理：跨节点退房要按
    // `sig:proom:{tenant}/{peer}` 反查，所以碰到带租户的帧就补一次（注册帧里没有租户）。
    PeerRef& ref = connection_peers_[connection->id()];
    ref.peer_id = connection->peer_id();
    if (!packet.header.tenant_id.empty()) ref.tenant_id = packet.header.tenant_id;
  }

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
  co_await AfterSessionPacket(std::move(session), type);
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

/// `room.*` 的失败回包：参数/房间号非法是客户端问题（不可重试），上限打满是背压
/// （可重试，客户端换个房间或稍后再进就是正解）。
wire::Error RoomRejectError(int status) {
  wire::Error error;
  if (status == UV_ENOSPC) {
    error.code = static_cast<std::uint32_t>(wire::ErrorCode::kOverloaded);
    error.message = "room capacity exceeded";
    error.retryable = true;
  } else if (status == UV_EINVAL) {
    error.code = static_cast<std::uint32_t>(wire::ErrorCode::kUnspecified);
    error.message = "room request invalid";
    error.retryable = false;
  } else {
    error.code = static_cast<std::uint32_t>(wire::ErrorCode::kInternalError);
    error.message = "room request failed";
    error.retryable = true;
  }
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

  const bool room_control = HasRooms() && IsRoomControlMsgType(tenant.header.tenant_msg_type);
  if (!room_control && !options_.on_tenant_message) {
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

  Result<std::string> handled = Error(UV_ENOTSUP);
  if (room_control) {
    // 跨节点房间走协程路径（目录与协调器都可能真的在等 I/O）；本地房间仍是同步的。
    if (room_remote_ != nullptr) {
      handled = co_await HandleRemoteRoomPacket(connection, tenant, packet.payload);
    } else {
      handled = HandleRoomPacket(connection, tenant, packet.payload);
    }
  } else {
    handled = co_await options_.on_tenant_message(connection, tenant);
  }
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
    if (room_control) {
      SendErrorReply(connection, packet, RoomRejectError(handled.error()));
    } else {
      SendErrorReply(connection, packet, TenantRetryableError("tenant handler failed"));
    }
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

Result<std::string> UvppdDaemon::HandleRoomPacket(
    const std::shared_ptr<AccessConnection>& connection, const wire::TenantPacket& tenant,
    const std::string& tenant_packet) {
  if (rooms_ == nullptr) return Error(UV_EINVAL);
  const std::string peer_id = connection != nullptr ? connection->peer_id() : std::string();
  if (peer_id.empty()) return Error(UV_EINVAL);  // 没注册的连接没有身份，进不了房间
  const std::string room_id = RoomIdOf(tenant);
  if (room_id.empty()) return Error(UV_EINVAL);

  const std::string_view type = tenant.header.tenant_msg_type;
  Result<RoomActionResult> action = Error(UV_EINVAL);
  if (type == kRoomJoinMsgType) {
    action = rooms_->Join(room_id, peer_id);
  } else if (type == kRoomLeaveMsgType) {
    action = rooms_->Leave(room_id, peer_id);
  } else if (type == kRoomFanoutMsgType) {
    action = rooms_->Announce(room_id, peer_id, tenant.header.tenant_id, tenant.header.app_id,
                              tenant_packet, NowMillis());
  }
  if (!action) return Error(action.error());
  RecordRoomAction(type, *action);
  return action->Describe();
}

void UvppdDaemon::RecordRoomAction(std::string_view type, const RoomActionResult& action) {
  if (type == kRoomJoinMsgType) {
    impl_->room_joins.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  if (type == kRoomLeaveMsgType) {
    impl_->room_leaves.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  impl_->room_announces.fetch_add(1, std::memory_order_relaxed);
  impl_->room_fanout_delivered.fetch_add(action.delivered, std::memory_order_relaxed);
  impl_->room_fanout_dropped.fetch_add(action.dropped, std::memory_order_relaxed);
  impl_->room_fanout_offline.fetch_add(action.offline, std::memory_order_relaxed);
  impl_->room_fanout_over_cap.fetch_add(action.over_cap, std::memory_order_relaxed);
}

Task<Result<std::string>> UvppdDaemon::HandleRemoteRoomPacket(
    const std::shared_ptr<AccessConnection>& connection, const wire::TenantPacket& tenant,
    const std::string& tenant_packet) {
  if (room_remote_ == nullptr) co_return Error(UV_EINVAL);
  const std::string peer_id = connection != nullptr ? connection->peer_id() : std::string();
  if (peer_id.empty()) co_return Error(UV_EINVAL);  // 没注册的连接没有身份，进不了房间
  const std::string room_id = RoomIdOf(tenant);
  if (room_id.empty()) co_return Error(UV_EINVAL);

  const std::string_view type = tenant.header.tenant_msg_type;
  Result<RoomActionResult> action = Error(UV_EINVAL);
  if (type == kRoomJoinMsgType) {
    action = co_await room_remote_->Join(tenant.header.tenant_id, room_id, peer_id);
  } else if (type == kRoomLeaveMsgType) {
    action = co_await room_remote_->Leave(tenant.header.tenant_id, room_id, peer_id);
  } else if (type == kRoomFanoutMsgType) {
    action = co_await room_remote_->Announce(tenant.header.tenant_id, room_id, peer_id,
                                            tenant.header.app_id, tenant_packet, NowMillis());
  }
  if (!action) co_return Error(action.error());
  RecordRoomAction(type, *action);
  co_return action->Describe();
}

Task<void> UvppdDaemon::ServeDeferred(std::shared_ptr<UvppdDaemon> self) {
  const auto tick = std::chrono::milliseconds(5);
  const auto refresh = self->options_.route_refresh;
  std::uint64_t next_sweep_ms = NowMillis() + static_cast<std::uint64_t>(refresh.count());
  while (!(self->peer_detach_closed_ && self->peer_detach_.empty())) {
    if (!self->peer_detach_.empty()) {
      PendingPeerDetach detach = std::move(self->peer_detach_.front());
      self->peer_detach_.pop_front();
      // 退房：目录写入失败只记账（连接已经没了，报错无处可去，残留靠下次 join 覆盖）。
      if (self->room_remote_ != nullptr && !detach.peer_id.empty()) {
        (void)co_await self->room_remote_->DropPeer(detach.tenant_id, detach.peer_id);
      }
      // 删路由：失败时 keeper 会保留在线标记，排空对账因此不会把残留当干净。
      if (self->session_route_ != nullptr && !detach.peer_id.empty()) {
        (void)co_await self->session_route_->OnDetached(detach.peer_id);
      }
      continue;
    }
    if (self->session_route_ != nullptr) {
      const std::uint64_t now = NowMillis();
      if (now >= next_sweep_ms || now > next_sweep_ms + static_cast<std::uint64_t>(refresh.count())) {
        next_sweep_ms = now + static_cast<std::uint64_t>(refresh.count());
        (void)co_await self->session_route_->Sweep(now);
        continue;
      }
    }
    co_await SleepFor(tick);
  }
  co_return;
}

void UvppdDaemon::OnAccessClosed(std::uint64_t connection_id) {
#if UVPP_HAS_REDIS
  OnConnectionClosed(connection_id);
#endif
  // 只有路由写侧（没有房间）时也要走这里：`sig:route` 的键必须随连接消失。
  if (!HasRooms() && session_route_ == nullptr) return;
  const auto it = connection_peers_.find(connection_id);
  if (it == connection_peers_.end()) return;
  const PeerRef ref = std::move(it->second);
  connection_peers_.erase(it);
  // 同一 peer 可能刚被新连接接管：还有活连接就别退房，否则会把接管后的会话踢出房间。
  if (ref.peer_id.empty() || access_ == nullptr ||
      access_->connections().FindByPeer(ref.peer_id) != nullptr) {
    return;
  }
  if (room_remote_ != nullptr || session_route_ != nullptr) {
    // 只入队：`on_closed` 是同步回调，在这里 `Spawn` 会把协程活到 loop 停止之后（收尾顺序
    // 靠不住）。消费由 `ServeDeferred()` 这条唯一的协程负责（退房 + 删路由）。
    if (peer_detach_.size() >= kMaxPendingPeerDetach) {
      peer_detach_.pop_front();
      peer_detach_overflow_ += 1;
    }
    peer_detach_.push_back(PendingPeerDetach{ref.tenant_id, ref.peer_id});
    // 单节点房间模式没有异步件，退房可以就地做完（老行为不变）。
    if (rooms_ != nullptr) {
      (void)rooms_->DropPeer(ref.peer_id);
    }
    return;
  }
  (void)rooms_->DropPeer(ref.peer_id);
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

Task<void> UvppdDaemon::AfterSessionPacket(std::shared_ptr<AccessConnection> connection,
                                           wire::PacketType type) {
  if (connection == nullptr) co_return;
  const auto state = sessions_->Connection(connection->id());
  if (!state.has_value() || !state->registered || state->peer_id.empty()) co_return;
  // 记下 peer → connection 的反向索引：`on_closed` 只拿到 connection_id，而退房与删路由
  // 都要 peer_id。注册帧自己进 `connection_peers_` 时还没有 peer（它在会话层才被赋值）。
  connection_peers_[connection->id()].peer_id = state->peer_id;

  // 只有 Redis 分支用得上；无 Redis 构建里它必须留着参数位但未使用。
  [[maybe_unused]] const std::int64_t now_ms = static_cast<std::int64_t>(NowMillis());
  /// 合并路径（`ConnLease` 的认领脚本顺手写了 `sig:route`）已经把这条路由写进 Redis 了，
  /// 这里只需要把 keeper 的在线集合对齐，别再多发一次 `SET`。
  bool route_written = false;
#if UVPP_HAS_REDIS
  if (lease_ != nullptr) {
    const std::string key = ConnectionKey(connection->id());
    const auto it = leased_peer_.find(connection->id());
    if (it == leased_peer_.end()) {
      auto claimed = co_await lease_->OnRegistered(state->peer_id, key, state->session_id,
                                                   TransportName(connection->transport()), now_ms);
      if (claimed) {
        leased_peer_.emplace(connection->id(), state->peer_id);
        if (lease_->route_merged() && session_route_ != nullptr) {
          session_route_->MarkPublished(state->peer_id, NowMillis());
          route_written = true;
        }
      }
    } else if (type == wire::PacketType::kHeartbeatRequest) {
      auto touched = co_await lease_->OnHeartbeat(it->second, key, now_ms);
      // 合并心跳已经把路由续了：只记账，不再多发一次 `PEXPIRE`。若路由键不在或被别人占了
      // （`route=false`），我们的连接还在，必须抢回来——那条分支走 keeper 的 `Put`。
      if (touched && touched->route_merged && session_route_ != nullptr &&
          session_route_->tracked(state->peer_id)) {
        if (touched->route) {
          session_route_->MarkRefreshed(state->peer_id, NowMillis());
        } else {
          (void)co_await session_route_->MarkReclaimed(state->peer_id, NowMillis());
        }
        route_written = true;
      }
    }
  }
#endif
  // `sig:route`：注册写一次、之后按心跳/任意上行包续期（节流在 keeper 里）。写失败只记
  // 指标不动连接——路由表是"加速器"不是"准入"，写不进去的后果是扇出退化成 offline。
  if (session_route_ != nullptr && !route_written) {
    if (!session_route_->tracked(state->peer_id) || type == wire::PacketType::kRegisterRequest) {
      (void)co_await session_route_->OnRegistered(state->peer_id, NowMillis());
    } else {
      (void)co_await session_route_->OnHeartbeat(state->peer_id, NowMillis());
    }
  }
  co_return;
}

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
  if (rooms_ != nullptr) {
    const auto& room_stats = rooms_->stats();
    gauge("uvppd_rooms", "rooms with at least one member", static_cast<double>(rooms_->room_count()));
    gauge("uvppd_room_members", "room memberships across all rooms",
          static_cast<double>(rooms_->member_total()));
    counter("uvppd_room_joins", "room.join frames accepted",
            static_cast<double>(room_stats.joins));
    counter("uvppd_room_join_duplicates", "room.join frames that were already members",
            static_cast<double>(room_stats.join_duplicates));
    counter("uvppd_room_join_rejected", "room.join frames rejected by capacity limits",
            static_cast<double>(room_stats.join_rejected));
    counter("uvppd_room_leaves", "room.leave frames that removed a membership",
            static_cast<double>(room_stats.leaves));
    counter("uvppd_room_announces", "room.fanout frames accepted",
            static_cast<double>(room_stats.broadcasts));
    counter("uvppd_room_fanout_frames", "PushDeliver frames built by room fan-out",
            static_cast<double>(room_stats.fanout_frames));
    counter("uvppd_room_fanout_delivered", "PushDeliver frames queued on a member connection",
            static_cast<double>(room_stats.delivered));
    counter("uvppd_room_fanout_dropped", "PushDeliver frames dropped by connection backpressure",
            static_cast<double>(room_stats.dropped));
    counter("uvppd_room_fanout_offline", "room members with no live connection on this node",
            static_cast<double>(room_stats.offline));
    counter("uvppd_room_fanout_rejected", "PushDeliver frames rejected at hard water",
            static_cast<double>(room_stats.rejected));
    counter("uvppd_room_fanout_over_cap", "members skipped because max_fanout_per_message was hit",
            static_cast<double>(room_stats.over_cap));
    counter("uvppd_room_members_evicted", "memberships removed when their connection closed",
            static_cast<double>(room_stats.evicted_on_close));
  }
  if (room_remote_ != nullptr) {
    const auto& remote_stats = room_remote_->stats();
    counter("uvppd_remote_room_joins", "cross-node room.join frames accepted",
            static_cast<double>(remote_stats.joins));
    counter("uvppd_remote_room_join_duplicates", "cross-node room.join frames already members",
            static_cast<double>(remote_stats.join_duplicates));
    counter("uvppd_remote_room_join_rejected", "cross-node room.join frames rejected by caps",
            static_cast<double>(remote_stats.join_rejected));
    counter("uvppd_remote_room_leaves", "cross-node room.leave frames that removed a member",
            static_cast<double>(remote_stats.leaves));
    counter("uvppd_remote_room_announces", "cross-node room.fanout frames accepted",
            static_cast<double>(remote_stats.broadcasts));
    counter("uvppd_remote_room_fanout_frames", "PushDeliver frames built by cross-node fan-out",
            static_cast<double>(remote_stats.fanout_frames));
    counter("uvppd_remote_room_fanout_delivered", "cross-node PushDeliver frames queued per node",
            static_cast<double>(remote_stats.delivered));
    counter("uvppd_remote_room_fanout_offline", "cross-node targets with no route (offline)",
            static_cast<double>(remote_stats.offline));
    counter("uvppd_remote_room_fanout_over_cap", "cross-node targets skipped by max_targets",
            static_cast<double>(remote_stats.over_cap));
    counter("uvppd_remote_room_fanout_excluded", "cross-node targets skipped by exclude_peers",
            static_cast<double>(remote_stats.excluded));
    counter("uvppd_remote_room_nodes", "distinct target nodes aggregated per announce (sum)",
            static_cast<double>(remote_stats.aggregated_nodes));
  }
  if (push_transport_ != nullptr) {
    const auto& transport_stats = push_transport_->stats();
    counter("uvppd_push_frames_sent", "sig:push batches published to peer nodes",
            static_cast<double>(transport_stats.sent_batches));
    counter("uvppd_push_deliveries_sent", "PushDeliver frames inside those batches",
            static_cast<double>(transport_stats.sent_frames));
    counter("uvppd_push_bytes_sent", "bytes published on sig:push channels",
            static_cast<double>(transport_stats.sent_bytes));
    counter("uvppd_push_oversize_batches", "batches rejected for exceeding max_batch_*",
            static_cast<double>(transport_stats.oversize_batches));
    counter("uvppd_push_publish_failures", "sig:push publishes that failed",
            static_cast<double>(transport_stats.publish_failures));
  }
  if (push_inbox_ != nullptr) {
    const auto& inbox_stats = push_inbox_->stats();
    counter("uvppd_push_inbox_batches", "sig:push batches received on this node",
            static_cast<double>(inbox_stats.batches));
    counter("uvppd_push_inbox_frames", "PushDeliver frames decoded from those batches",
            static_cast<double>(inbox_stats.frames));
    counter("uvppd_push_inbox_malformed", "sig:push batches rejected as malformed",
            static_cast<double>(inbox_stats.malformed));
    counter("uvppd_push_inbox_delivered", "frames written to local connections",
            static_cast<double>(inbox_stats.delivered));
    counter("uvppd_push_inbox_offline", "frames for peers with no local connection",
            static_cast<double>(inbox_stats.offline));
    counter("uvppd_push_inbox_dropped", "frames dropped by connection backpressure",
            static_cast<double>(inbox_stats.dropped));
  }
  if (session_route_ != nullptr) {
    const auto& route_stats = session_route_->stats();
    counter("uvppd_route_published", "sig:route keys written (peer on this node)",
            static_cast<double>(route_stats.published));
    counter("uvppd_route_refreshed", "sig:route TTL refreshes that hit our own key",
            static_cast<double>(route_stats.refreshed));
    counter("uvppd_route_reclaimed", "sig:route keys taken back after another node overwrote them",
            static_cast<double>(route_stats.reclaimed));
    counter("uvppd_route_retracted", "sig:route keys deleted on disconnect/shutdown",
            static_cast<double>(route_stats.retracted));
    counter("uvppd_route_retract_skipped", "sig:route deletes skipped (key now owned elsewhere)",
            static_cast<double>(route_stats.retract_skipped));
    counter("uvppd_route_publish_failures", "sig:route writes that failed",
            static_cast<double>(route_stats.publish_failures));
    counter("uvppd_route_refresh_failures", "sig:route TTL refreshes that failed",
            static_cast<double>(route_stats.refresh_failures));
    counter("uvppd_route_retract_failures", "sig:route deletes that failed",
            static_cast<double>(route_stats.retract_failures));
    counter("uvppd_route_throttled", "sig:route refreshes skipped by the refresh interval",
            static_cast<double>(route_stats.throttled));
    counter("uvppd_route_sweeps", "sig:route background sweeps",
            static_cast<double>(route_stats.sweeps));
    counter("uvppd_route_tracked", "peers currently published by this node",
            static_cast<double>(session_route_->live()));
  }
  counter("uvppd_drain_stale_routes", "sig:route keys still pointing here after the last drain",
          static_cast<double>(impl_->drain_stale_routes.load(std::memory_order_relaxed)));
  counter("uvppd_drain_route_errors", "drains where sig:route reconcile returned an error",
          static_cast<double>(impl_->drain_route_errors.load(std::memory_order_relaxed)));
  counter("uvppd_connections_rejected_draining",
          "new connections refused because the node was already draining",
          static_cast<double>(impl_->rejected_draining.load(std::memory_order_relaxed)));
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
  // 外部件挂在末尾（QUIC 监听层的 `uvppd_quic_*` 就从这里进来）：本层不认识它们，
  // 也就不需要为了让几个计数可见而反向依赖监听层。
  if (metrics_appender_) {
    std::string extra = metrics_appender_();
    if (!extra.empty()) {
      if (text.empty() || text.back() != '\n') text += '\n';
      text += extra;
    }
  }
  return text;
}

void UvppdDaemon::SetMetricsAppender(std::function<std::string()> appender) {
  metrics_appender_ = std::move(appender);
}

}  // namespace signaling
}  // namespace uvpp
