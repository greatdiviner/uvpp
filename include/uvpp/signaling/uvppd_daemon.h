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
#include <uvpp/signaling/redis_media.h>
#include <uvpp/signaling/room_service.h>
#include <uvpp/signaling/signaling_wire.h>
#include <uvpp/store/redis/redis_connection.h>

#include <chrono>
#include <cstdint>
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

struct UVPP_API UvppdOptions {
  /// 节点标识（registry / 指标标签用）；空时由 `Create()` 生成 `node-<8 hex>`。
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

  /// 房间扇出（L9 第十五片）：非 0 时 `Create()` 建一个 `RoomService`，`room.join` /
  /// `room.leave` / `room.fanout` 三类租户消息由进程外壳直接处理，**不进**
  /// `on_tenant_message`。关掉时这三类消息照旧落到业务钩子（老行为不变）。
  bool enable_rooms = false;
  RoomServiceOptions room_options{};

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
  Result<void> InstallSignalHandlers();

  /// 接管一条已建连的字节流（QUIC 后端 / 测试注入都走这里）。
  Task<Result<void>> AcceptStream(wire::TransportType transport,
                                  std::shared_ptr<Stream> stream);

  UvppdHealth health() const;
  /// Prometheus 文本（本层自己拼，含 `uvppd_*` 指标与 `guard_*` 计数）。
  std::string MetricsText() const;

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
  /// connection_id → peer_id（房间退房要按 peer 找，连接关闭回调只给得到 id）。
  std::map<std::uint64_t, std::string> connection_peers_;
  Task<void> DispatchTenantPacket(std::shared_ptr<AccessConnection> connection,
                                  wire::Packet packet);
  /// `room.*` 保留类型的处理：进/退房与一次扇出，返回进 `Ack.message` 的描述串。
  Result<std::string> HandleRoomPacket(const std::shared_ptr<AccessConnection>& connection,
                                       const wire::TenantPacket& tenant,
                                       const std::string& tenant_packet);
  /// 连接关闭收尾（房间退房 + Redis 租约释放）；`on_closed` 回调里跑。
  void OnAccessClosed(std::uint64_t connection_id);
#if UVPP_HAS_REDIS
  Task<void> AfterSessionPacket(std::shared_ptr<AccessConnection> connection,
                                wire::PacketType type);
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
  std::uint64_t started_ms_ = 0;
  bool started_ = false;
  bool stopping_ = false;
};

}  // namespace signaling
}  // namespace uvpp
