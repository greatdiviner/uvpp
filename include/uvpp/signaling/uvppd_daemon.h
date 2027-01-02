// uvpp - uvppd 进程外壳装配（PLAN-SIGNALING §14 L9 第一片）。
//
// SPDX-License-Identifier: MIT
//
// 把 L2–L8 攒下的件装成「一个进程同时承载 Access 与 Signaling」的最小可跑外壳：
//
//   * 监听：TLS/TCP（可选）+ WSS（可选）；都为空时只做「空载运行」，测试用。
//   * 会话：`AccessSessionService`（Handshake / Register / Heartbeat）+ 内存凭证与
//     会话存储；生产装配时换成 Redis 实现，接口不变。
//   * 护栏：`SignalingGuard` 的**连接档 / 租户档 / 服务端档**逐帧进门；被拒直接回
//     `Error{RATE_LIMITED, retry_after_ms}`，不再交给会话层，也不推进会话状态。
//     `trace_id` 缺失时按连接补一个，贯穿后续日志与指标。
//   * 排空：SIGTERM/SIGINT → `AccessLifecycle` 进 DRAINING → `AccessDrainer::Drain`
//     （`stop_after_empty=true`）→ `AccessServer::Shutdown(grace)`；健康检查在排空期
//     返回 `draining`，负载均衡据此摘流。
//   * 观测：`health()` 给 `/healthz`，`MetricsText()` 给 `/metrics`（Prometheus 文本，
//     不引 prometheus-cpp）。
//
// 这一片**不**包含：`apps/uvppd` 可执行文件与命令行解析、Redis 版会话/幂等/nonce 写
// 路径、部署 compose 与整链压测——按 §14 L9 的后续切片交付，本片先把「装配 +
// 护栏 + 排空 + 健康/指标」做成可单测的对象。
//
// 线程模型：`Create` 在 loop 线程调用（与 `AccessServer::Create` 一致）；`health()`
// 与 `MetricsText()` 可跨线程读（内部走 `AccessServer::stats()` 的原子快照）；
// `Start()` / `Stop()` 是协程，必须在 loop 线程跑。
//

#pragma once

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/core/task.h>
#include <uvpp/signaling/access.h>
#include <uvpp/signaling/access_drain.h>
#include <uvpp/signaling/access_session.h>
#include <uvpp/signaling/guard.h>
#include <uvpp/signaling/guard_async.h>
#include <uvpp/signaling/kick_channel.h>
#include <uvpp/signaling/push_delivery.h>
#include <uvpp/signaling/push_node_link.h>
#include <uvpp/signaling/session_route.h>
#include <uvpp/signaling/redis_media.h>
#include <uvpp/signaling/room_directory.h>
#include <uvpp/signaling/room_remote.h>
#include <uvpp/signaling/room_service.h>
#include <uvpp/signaling/signaling_cluster.h>
#include <uvpp/signaling/signaling_wire.h>
#include <uvpp/store/redis/redis_connection.h>

#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace uvpp {

class Loop;
class Stream;

namespace signaling {

/// 跨节点房间的装配参数（PLAN-SIGNALING §14 L9 第十八片）。
///
/// 第十五片的 `RoomService` 是**单节点**真相（成员表在进程内存里），第十六/十七片把
/// "目录 + 协调器 + 帧传输 + 收件箱"做成了可单测的件，但**进程外壳里一个都没装**。
/// 这一片把四件装进 `uvppd`：给定总线、路由、目录，`Create()` 就自带跨节点房间。
///
/// 四个注入点各自对应一份**权威来源**，`uvppd` 不替它们做决定：
///   * `bus`       → `sig:push:{node}`（跨节点扇出帧），可用 `MemoryBus`（单进程）或
///                   `RedisClusterBus`（真集群）；
///   * `routes`    → `sig:route:{peer_id}` = node_id（peer 落在哪个节点）；
///   * `directory` → `sig:room:{tenant}/{room}` / `sig:proom:{tenant}/{peer}`（成员表）；
///   * `fallback`  → `sig:deliver:{node}`（对端不在线时的兜底队列）；为空则用内存版。
///
/// **与 `enable_rooms` 互斥**：两个都开会得到两份"谁在房间里"的真相，`Create()` 直接
/// `UV_EINVAL`。要跨节点就关掉 `--rooms`。
struct UVPP_API UvppdRemoteRooms {
  std::shared_ptr<ClusterBus> bus;
  std::shared_ptr<PushRouteResolver> routes;
  std::shared_ptr<RoomDirectory> directory;
  std::shared_ptr<PushFallbackStore> fallback;
  PushDeliveryOptions push{};
  RoomRemoteOptions room{};
  ClusterBusPushOptions transport{};
};

/// 跨节点房间的装配参数（`options.remote_rooms` 非空即启用）。
struct UVPP_API UvppdOptions {  /// 节点标识（registry / 指标标签用）；空时由 `Create()` 生成 `node-<8 hex>`。
  std::string node_id;
  std::string region;

  /// 监听配置；两个都为空表示「空载」运行（只跑状态机/护栏/排空）。
  std::optional<Endpoint> tls_tcp_bind;
  std::shared_ptr<TlsContext> tls;
  std::optional<Endpoint> wss_bind;
  std::string wss_path = "/ws";
  std::shared_ptr<TlsContext> wss_tls;

  std::size_t max_connections = 1024;
  std::chrono::milliseconds heartbeat_interval{15'000};
  std::chrono::milliseconds heartbeat_timeout{45'000};

  /// RegisterResponse 里下发的接入点列表（L4 的 `EndpointList` 接进来后由 provider 替换）。
  std::uint64_t endpoint_list_version = 1;
  std::vector<wire::Endpoint> endpoints;

  /// 三档限流默认值（连接 20/s 突发 40、租户 200/s 突发 400、服务端 10000/s 突发 20000）。
  ThreeTierRateLimitOptions rate_limit{};

  /// 排空参数；`reason` 会被覆盖成实际触发原因（`sigterm` / `shutdown` / `rolling_upgrade`）。
  AccessDrainOptions drain{};

  /// `Shutdown()` 的宽限期（排空结束后再等连接退场）。
  std::chrono::milliseconds shutdown_grace{5000};

  /// 排空开始的钩子：`Stop()` 置 `stopping_` 后同步调一次（无论 Stop 是信号触发还是显式调用）。
  ///
  /// 存在的意义只有一个：**让排空在日志里留下时间点**。排空本身可能只有 1 ms（空载时
  /// `Drain` 四条件立即满足），轮询 `health()` 抓不到 `draining` 这个中间态；滚动重启出问题时
  /// "它什么时候开始不收新连接"必须有答案。回调在 loop 线程同步执行，不得阻塞。
  std::function<void()> on_drain_start;

  /// 房间扇出（L9 第十五片）：非 0 时 `Create()` 建一个 `RoomService`，`room.join` /
  /// `room.leave` / `room.fanout` 三类租户消息由进程外壳直接处理，**不进**
  /// `on_tenant_message`。关掉时这三类消息照旧落到业务钩子（老行为不变）。
  bool enable_rooms = false;
  RoomServiceOptions room_options{};

  /// 跨节点房间（第十八片）：非空即启用，与 `enable_rooms` 互斥。
  std::optional<UvppdRemoteRooms> remote_rooms;

  /// `sig:route:{peer_id}` 的写侧（第十九片）。非空时每条会话注册都会把自己写成
  /// "在这个节点"，心跳/定时续期刷 TTL，断开按 owner 删；为空则完全不碰路由表
  /// （跨节点扇出会把本节点上的 peer 当成 offline，只有单节点部署才该这样配）。
  ///
  /// 生产用 `RedisPushRouteWriter`（与 `remote_rooms.routes` 的
  /// `RedisPushRouteResolver` 是同一套键）；单测/单机用 `MemoryPushRouteWriter`。
  std::shared_ptr<PushRouteWriter> push_route_writer;
  /// `sig:route` 的 TTL 与续期间隔；必须 `ttl > refresh`，否则 `Create()` 拒绝。
  std::chrono::milliseconds route_ttl{kSessionRouteTtl};
  std::chrono::milliseconds route_refresh{kSessionRouteRefresh};

  /// 日志脱敏盐；空表示不加盐（仅测试）。
  std::string redaction_salt;

  /// SIGTERM/SIGINT 是否自动接线；测试里关掉，直接调 `Stop()`。
  bool install_signals = true;
  bool include_sigint = true;

  /// 租户上行消息（`PacketType::kTenantMessage`）的业务处理点。
  ///
  /// 返回值进 `Ack.message`，同时作为幂等回放的结果；回 `Result` 错误则回 `Error` 并释放
  /// 占位（客户端可用同一 `client_msg_id` 重试）。为空 = 本进程不承载租户业务，租户包一律
  /// 回 `Error{kUnspecified, retryable=true}`（fail-closed，不静默丢包）。
  std::function<Task<Result<std::string>>(std::shared_ptr<AccessConnection>,
                                          const wire::TenantPacket&)>
      on_tenant_message;

#if UVPP_HAS_REDIS
  /// `sig:conn` 连接身份注册表（UVPP_REDIS=ON 才有）。为空 = 不做接管/踢线，
  /// 行为与 L9 第一/二片完全一致。
  std::shared_ptr<RedisConnRegistry> conns;
  /// `sig:processed` / `sig:nonce` 的异步端口；非空时租户包准入走协程版
  /// `SignalingGuardAsync`（幂等往返不占 loop 线程），为空则走 `SignalingGuard` 的同步幂等。
  std::shared_ptr<AsyncIdempotencyStore> idempotency;
  /// 跨节点踢线发布端：接管到"前主在别的节点"时 `PUBLISH sig:kick`。为空 = 只计数不通知。
  std::shared_ptr<KickPublisher> kick_publisher;
  /// 跨节点踢线的订阅连接（pub/sub 模式，`UVPP_HAS_REDIS` 才有）。非空时 `Create()`
  /// 用它建 `KickSubscriber`（回调直接打到本 daemon 的本地踢线），`Start()` 起消费循环。
  std::shared_ptr<store::redis::Subscriber> kick_source;
#endif
};

/// `/healthz` 的返回体。
struct UVPP_API UvppdHealth {
  /// `"ok"`（ACTIVE）/ `"draining"`（DRAINING）/ `"starting"`（REGISTERED）/
  /// `"stopped"`（EMPTY/STOPPED）。
  std::string status;
  AccessPhase phase = AccessPhase::kRegistered;
  bool serving = false;
  std::size_t connections = 0;
  std::uint64_t uptime_ms = 0;
  std::string node_id;
  std::string version;

  bool healthy() const noexcept { return status == "ok" || status == "draining"; }
};

/// 一个进程内的 Access + Signaling 外壳。
class UVPP_API UvppdDaemon final : public std::enable_shared_from_this<UvppdDaemon> {
 public:
  /// 装配 `AccessSessionService` + `AccessServer` + `SignalingGuard`。
  /// `authenticator` 为空时用内存实现（会预置一个 `peer-…` 凭证，供自测）；
  /// `store` 为空时用 `MemoryAccessSessionStore`。
  static Result<std::shared_ptr<UvppdDaemon>> Create(
      Loop* loop, UvppdOptions options,
      std::shared_ptr<AccessPeerAuthenticator> authenticator = {},
      std::shared_ptr<AccessSessionStore> store = {});

  /// 起监听（若有）并进 ACTIVE；已经启动过返回 `UV_EALREADY`。
  Task<Result<void>> Start();

  /// 排空 + 停监听 + 关连接。`reason` 写进 `MigrateNotify.reason` 与报告。
  /// 空载（0 连接）时直接 EMPTY → STOPPED。
  Task<Result<AccessDrainReport>> Stop(std::string reason = "shutdown");

  /// 装 SIGTERM/SIGINT → `Stop("sigterm")`；已装过则复用。
  ///
  /// `stop_loop_after_drain`：排空做完之后顺手 `Loop::Stop()`，让 `loop->Run()` 返回、
  /// 进程外壳去关监听并退出。**这是进程级语义**，所以默认开：一个收到 SIGTERM 的守护
  /// 进程排空完了却继续 `Run()`，运维只能再补一枪 SIGKILL——而且那时信号处理器已被
  /// `Stop()` 里的 `signals_.Stop()` 摘掉，第二枪 SIGTERM 会直接按默认处置杀死进程
  /// （退出码 143，没有任何收尾日志）。嵌入方（测试、宿主进程里跑多实例）自己驱动
  /// `Stop()` 时传 `false`，退出时机由自己决定。
  Result<void> InstallSignalHandlers(bool stop_loop_after_drain = true);

  /// 接管一条已建连的字节流（QUIC 后端 / 测试注入都走这里）。
  ///
  /// **排空期（`Stop()` 已经开始）返回 `UV_ECANCELED` 并直接关掉 |stream|**：本节点
  /// 已经摘掉注册、随后会给存量连接下发 `MigrateNotify`，让新连接再注册进来等于自己
  /// 拆自己的排空条件（新连接把 `sig:route` 写回去，`Drain` 永远等不到 `live()==0`）。
  /// 拒绝的条数进 `uvppd_connections_rejected_draining`。客户端看到的是"这条接入点不
  /// 收"，按接入点列表重试下一个入口即可——这正是排空想要的语义。
  Task<Result<void>> AcceptStream(wire::TransportType transport,
                                  std::shared_ptr<Stream> stream);

  /// 是否还接受新连接（= `Stop()` 没开始）。监听层可用它在 accept 之后、握手之前
  /// 直接省掉一次 TLS/QUIC 建立；`AcceptStream` 自己也判，两处不冲突。
  bool accepting_new_connections() const noexcept { return !stopping_; }

  UvppdHealth health() const;
  /// Prometheus 文本（本层自己拼，含 `uvppd_*` 指标与 `guard_*` 计数）。
  ///
  /// `metrics_appender` 的输出会原样追加在末尾：外部件（`apps/uvppd` 的 QUIC 监听层）
  /// 由此把自己的计数挂进同一个 `/metrics`，而不必让 daemon 反向依赖监听层。空则不追加。
  std::string MetricsText() const;

  /// 装/换一个"额外指标"来源（可传空来摘掉）。线程语义与 `MetricsText()` 一致：
  /// 只在调用方线程读写，不保证跨线程无锁。
  void SetMetricsAppender(std::function<std::string()> appender);

#if UVPP_HAS_REDIS
  /// 运行期接上 `sig:kick` 订阅连接（`apps/uvppd` 在 Redis 可用时调；也可换连接后重接）。
  /// 已接过返回 `UV_EALREADY`；`subscriber` 为空返回 `UV_EINVAL`。断线不再自愈——要自愈
  /// 用 `AttachKickChannel()`。
  Result<void> AttachKickSource(std::shared_ptr<store::redis::Subscriber> subscriber);

  /// 接上 `sig:kick` 通道并**自带断线自愈**：内部先 Dial 一条独占连接建
  /// `Subscriber` / `KickSubscriber`，此后每次断线都按 |policy| 退避重拨、`Reattach`
  /// 重放订阅、继续消费。首次 Dial 失败不算致命（Redis 比进程晚起来是常态），
  /// 只要策略允许就继续重试。`endpoint` 为空或解析失败 → `UV_EINVAL`；
  /// 已经接过（`AttachKickSource` 或本函数）→ `UV_EALREADY`。
  Result<void> AttachKickChannel(std::string endpoint,
                                 store::redis::Connection::Options connection_options,
                                 store::redis::Connection::DialOptions dial_options,
                                 KickReconnectOptions policy = {});

  /// `sig:conn` 租约（没配 `conns` 时为空）。
  std::shared_ptr<ConnLease> lease() const noexcept { return lease_; }
#endif

  /// 房间服务；`enable_rooms == false` 时为 nullptr。
  RoomService* rooms() const noexcept { return rooms_.get(); }

  /// 跨节点房间门面（`remote_rooms()` 非空即启用）；未配置时为 nullptr。
  RoomRemote* remote_rooms() const noexcept { return room_remote_.get(); }
  /// 本地投递器（背压/离线判定；跨节点与本地扇出共用这一份）。
  LocalPushDispatcher* local_push() const noexcept { return local_push_.get(); }
  /// 扇出协调器（`remote_rooms()` 同时非空）；未配置时为 nullptr。
  PushCoordinator* push() const noexcept { return push_.get(); }
  /// `sig:push:{node}` 收件箱；未配置时为 nullptr。
  PushNodeInbox* push_inbox() const noexcept { return push_inbox_.get(); }
  /// 还没被消费掉的断开收尾条数（退房 + 删路由）；排空期与测试都用它。
  std::size_t pending_peer_detach() const noexcept { return peer_detach_.size(); }
  /// `sig:route` 写侧记账；没配 `push_route_writer` 时为 nullptr。
  SessionRouteKeeper* session_route() const noexcept { return session_route_.get(); }

  AccessServer& access() noexcept { return *access_; }
  AccessSessionService& sessions() noexcept { return *sessions_; }
  SignalingGuard& guard() noexcept { return *guard_; }
  AccessLifecycle& lifecycle() noexcept { return lifecycle_; }
  const UvppdOptions& options() const noexcept { return options_; }
  Loop* loop() const noexcept { return loop_; }

  /// 上行帧入口（`AccessServer` 的 handler 内部也调它；测试可直接调）。
  Task<void> HandlePacket(std::shared_ptr<AccessConnection> connection, wire::Packet packet);

  ~UvppdDaemon();

 private:
  UvppdDaemon();
  /// 收到 SIGTERM/SIGINT 后跑一次 `Stop()`，再按 `stop_loop_after_drain_` 决定是否停 loop。
  Task<void> SignalShutdown();

  Task<void> ServeUntilStopped();

  struct Impl;
  std::shared_ptr<Impl> impl_;
  Loop* loop_ = nullptr;
  UvppdOptions options_{};
  std::shared_ptr<AccessServer> access_;
  std::shared_ptr<AccessSessionService> sessions_;
  std::unique_ptr<SignalingGuard> guard_;
  AccessLifecycle lifecycle_;
  AccessShutdownSignals signals_;
  std::shared_ptr<RoomService> rooms_;
  /// `MetricsText()` 末尾追加的外部指标来源（QUIC 监听层用它挂 `uvppd_quic_*`）。
  std::function<std::string()> metrics_appender_;
  /// 跨节点房间的四件（第十八片）：本地投递器 → 帧传输 → 协调器 → 门面 → 收件箱。
  std::unique_ptr<LocalPushDispatcher> local_push_;
  std::shared_ptr<ClusterBusPushTransport> push_transport_;
  std::shared_ptr<PushCoordinator> push_;
  std::shared_ptr<RoomRemote> room_remote_;
  std::shared_ptr<PushNodeInbox> push_inbox_;
  /// connection_id → (tenant_id, peer_id)：房间退房要按 peer 找，连接关闭回调只给得到 id；
  /// 跨节点退房还得多一个 tenant（`sig:proom:{tenant}/{peer}` 是按租户分区的）。
  struct PeerRef {
    std::string tenant_id;
    std::string peer_id;
  };
  /// 断开后要做的异步收尾（退房 + 删路由）的一条；`on_closed` 里**只入队**，不起协程。
  struct PendingPeerDetach {
    std::string tenant_id;
    std::string peer_id;
  };
  std::map<std::uint64_t, PeerRef> connection_peers_;
  /// 待收尾队列（跨节点房间 / 路由写侧任一启用才有内容）；上限之外丢最老的。
  std::deque<PendingPeerDetach> peer_detach_;
  bool peer_detach_closed_ = false;
  std::uint64_t peer_detach_overflow_ = 0;
  /// `sig:route` 写侧记账（第十九片）；`push_route_writer` 为空时为 nullptr。
  std::shared_ptr<SessionRouteKeeper> session_route_;
  /// 本进程是否承载房间（本地或跨节点）；`room.*` 是否进业务钩子看它。
  bool HasRooms() const noexcept { return rooms_ != nullptr || room_remote_ != nullptr; }
  Task<void> DispatchTenantPacket(std::shared_ptr<AccessConnection> connection,
                                  wire::Packet packet);
  /// `room.*` 保留类型的处理：进/退房与一次扇出，返回进 `Ack.message` 的描述串。
  Result<std::string> HandleRoomPacket(const std::shared_ptr<AccessConnection>& connection,
                                       const wire::TenantPacket& tenant,
                                       const std::string& tenant_packet);
  /// 跨节点版（协程）：同三类消息，I/O 都在目录与协调器里。**参数只在 caller 帧存活期内
  /// 使用**，调用方必须当场 `co_await`，不可把 Task 存起来。
  Task<Result<std::string>> HandleRemoteRoomPacket(
      const std::shared_ptr<AccessConnection>& connection, const wire::TenantPacket& tenant,
      const std::string& tenant_packet);
  /// 本地/跨节点共用的房间计数（三种消息类型的指标各自一份）。
  void RecordRoomAction(std::string_view type, const RoomActionResult& action);
  /// 唯一的"断开收尾 + 路由续期"协程（`Start()` 起，`Stop()` 收尾）。目录与路由写都是
  /// I/O，但**绝不能**在同步的 `on_closed` 里 `Spawn`——那个协程会活过 loop 的停止，
  /// 收尾顺序就靠不住了。它按一跳做两件事：先清空待收尾队列，再按 `route_refresh` 到点
  /// 扫一遍 `sig:route`（空闲连接没有包可驱动续期，只能靠这条扫）。
  ///
  /// `self` 是**必须**的：这条协程会 `co_await SleepFor` 挂在 loop 上，调用方忘了 `Stop()`
  /// 就直接销毁 daemon 时，裸 `this` 会在定时器到期复活时被写坏（实测：崩在无关的下一
  /// 个用例里）。持有 `self` 的代价是"忘记 Stop 就泄漏一个 daemon"，这比 UB 好。
  Task<void> ServeDeferred(std::shared_ptr<UvppdDaemon> self);
  /// 连接关闭收尾（房间退房 + Redis 租约释放）；`on_closed` 回调里跑。
  void OnAccessClosed(std::uint64_t connection_id);
  /// 会话包处理之后：`sig:conn` 租约（Redis）与 `sig:route` 路由写入。
  Task<void> AfterSessionPacket(std::shared_ptr<AccessConnection> connection,
                                wire::PacketType type);
#if UVPP_HAS_REDIS
  void OnConnectionClosed(std::uint64_t connection_id);
  void KickConnection(std::string_view previous_node, std::string_view previous_connection_id);
  /// 只踢本节点上的连接（跨节点通知与本地接管共用这一段）。
  void KickLocalConnection(std::string_view connection_key);
  /// Dial + 订阅 + 逐条消费；断线后按 `kick_policy_` 自愈，只在"放弃/取消"时返回。
  Task<void> ServeKickChannel();
  /// 把接管通知发到 `sig:kick`（fire-and-forget，失败只记账）。
  Task<void> PublishKick(KickNotice notice);
  std::shared_ptr<ConnLease> lease_;
  std::shared_ptr<KickPublisher> kick_publisher_;
  std::shared_ptr<KickSubscriber> kick_subscriber_;
  /// `AttachKickChannel()` 记录的拨号目标与策略（`ServeKickChannel` 每轮从这里取）。
  std::string kick_endpoint_;
  store::redis::Connection::Options kick_conn_options_;
  store::redis::Connection::DialOptions kick_dial_options_;
  KickReconnectOptions kick_policy_;
  /// 已经有人要求接通道（不管当前有没有连上）：防止重复起消费循环。
  bool kick_requested_ = false;
  /// loop 线程内使用：connection_id → peer_id（关连接时按 peer 释放租约）。
  std::map<std::uint64_t, std::string> leased_peer_;
#endif
#if UVPP_HAS_REDIS
  std::shared_ptr<SignalingGuardAsync> tenant_admission_;
#endif
  /// 排空完成后是否替调用方停 loop（见 `InstallSignalHandlers`）。
  bool stop_loop_after_drain_ = true;
  std::uint64_t started_ms_ = 0;
  bool started_ = false;
  bool stopping_ = false;
};

}  // namespace signaling
}  // namespace uvpp
