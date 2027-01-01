// uvpp - signaling 集群化（S6）：路由表 / 消息总线 / 共享离线队列 / 优雅排空。
//
// SPDX-License-Identifier: MIT
//
// 设计取舍见 docs/DESIGN.md「S6 落地」与 docs/PLAN-PCDN-SERVICES.md §3.6。
//
// 这一层把 `signaling::ClusterRouter`（`signaling_router.h` 已经给出的"台账 + 对端链路"）
// 真正接到集群基础设施上：
//
//   * 路由表：`sig:route:{client_id}` = `node_id`（TTL 60 s，心跳每 20 s 续期）。
//     `RedisRoutingStore` 实现既有 `RoutingStore` 端口，值就是节点名——**路由表是提示
//     不是权威**，投递到对端发现会话不在那儿时按 `Status::kSessionMoved` 处理。
//   * 跨节点投递：`PUBLISH sig:bus:{node_id}`，payload 是既有 `Envelope` 原样字节。
//     `ClusterBus` 抽象出"发布/订阅"两件事：`MemoryBus` 供单机集成测试，
//     `RedisBusLink` 把 `PeerLink::Send` 落到 Redis PUBLISH；`ClusterBusInbox` 收到帧后
//     解析成 `Envelope` 交给 `ClusterRouter::Handle(nullptr, frame)` 注入本地会话。
//     pub/sub 本身不可靠，关键消息（token 下发、任务）由上层 RPC 兜底 + 客户端重试。
//   * 离线：`sig:offline:{client_id}` LIST，上限 200 条、TTL 15 min。`MemoryOfflineStore`
//     与 `RedisOfflineStore` 都实现 `OfflineStore`；`ServerDependencies::offline` 配了它时，
//     没有活会话的可靠帧落共享队列，握手后按 seq 有界重放并清空，重复由会话层 dedupe 拦掉。
//   * 容量准入：`SelectAdmissionTarget` 只做"本节点满了就重定向到未满节点"的选择，
//     不新增直接拒绝路径（各节点连接数/容量由 registry 提供）。
//   * 优雅排空：`ClusterDrainer::Drain` = 摘注册回调 → 对每个在线客户端发
//     `policy{reconnect_to}` + `bye{kMigrate}` → 等 in-flight 会话归零（≤ 10 s）。
//
// Redis 介质的实现与 `registry::RedisStore` 同一套路：一个极窄的 `RedisCommandExecutor`
// 端口，生产实现是 `ClientRedisExecutor`（借池连接执行），测试用假执行器在无 Redis
// 的构建里跑命令拼装与应答解析。
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>
#include <uvpp/core/cancel.h>
#include <uvpp/core/result.h>
#include <uvpp/core/task.h>
#include <uvpp/signaling/signaling.h>
#include <uvpp/signaling/signaling_router.h>

#if UVPP_HAS_REDIS
// `KickReconnectOptions` / `KickReconnectDelay` / `KickSubscriber::Dialer`：pub/sub 通道的
// 退避与重拨策略与 `sig:kick` 完全同形，`RedisClusterBus` 直接复用，不再复制一套。
#include <uvpp/signaling/kick_channel.h>
#include <uvpp/store/redis/redis_client.h>
#include <uvpp/store/redis/redis_resp.h>
#include <uvpp/store/redis/redis_subscriber.h>
#endif

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace uvpp {
namespace signaling {

// ---------------------------------------------------------------------------
// 集群常量与键名
// ---------------------------------------------------------------------------

inline constexpr std::chrono::milliseconds kClusterRouteTtl{60'000};
inline constexpr std::chrono::milliseconds kClusterRouteRefresh{20'000};
inline constexpr std::size_t kClusterOfflineLimit = 200;
inline constexpr std::chrono::milliseconds kClusterOfflineTtl{15 * 60'000};
inline constexpr std::chrono::milliseconds kClusterDrainTimeout{10'000};

/// 集群键名（与 PLAN §4.1 键表一致）。`prefix` 默认 `sig`，测试/多租户可换前缀。
struct UVPP_API ClusterKeys {
  std::string prefix = "sig";

  /// `sig:route:{client_hex}`（STRING，值为 node_id）
  std::string Route(const ClientId& client) const;
  /// `sig:bus:{node}`（pub/sub 频道）
  std::string Bus(std::string_view node) const;
  /// `sig:offline:{client_hex}`（LIST，RPUSH 尾插 / LRANGE 顺序重放）
  std::string Offline(const ClientId& client) const;
  /// `sig:sess:{session_hex}`（STRING，值为 client_hex；仅用于 `Remove(session)` 清理，
  /// 因为路由表的 value 按规格只存 node_id）
  std::string Session(const SessionId& session) const;
};

// ---------------------------------------------------------------------------
// 跨节点消息总线
// ---------------------------------------------------------------------------

/// pub/sub 的抽象：按 node 发布一帧原始字节，订阅该 node 频道收到同样字节。
///
/// 返回 `Result<void>` 是因为"发布失败"（Redis 断了/连接不可用）和"没有订阅者"是两
/// 回事：前者要让调用方把 `PeerLink::Send` 判成失败，后者是正常投递结果（0）。
class UVPP_API ClusterBus {
 public:
  using Deliver = std::function<Task<void>(std::string_view payload)>;

  virtual ~ClusterBus() = default;
  virtual Task<Result<void>> Publish(std::string_view node, std::string_view payload) = 0;
  /// 每个 node 一个订阅回调（重复订阅覆盖旧的）。回调在发布方/泵所在 loop 上同步调用。
  virtual void Subscribe(std::string_view node, Deliver on_payload) = 0;
  virtual void Unsubscribe(std::string_view node) = 0;
};

/// 进程内总线：同进程多节点集成测试用，语义与 `sig:bus:{node}` 一致（无订阅者 = 成功）。
class UVPP_API MemoryBus final : public ClusterBus {
 public:
  Task<Result<void>> Publish(std::string_view node, std::string_view payload) override;
  void Subscribe(std::string_view node, Deliver on_payload) override;
  void Unsubscribe(std::string_view node) override;

  bool subscribed(std::string_view node) const;
  std::size_t subscriber_count() const noexcept { return subscribers_.size(); }

 private:
  std::map<std::string, Deliver, std::less<>> subscribers_;
};

/// 把 `PeerLink::Send` 落到 `ClusterBus::Publish(node, EncodeFrame(frame))`。
class UVPP_API MemoryBusLink final : public PeerLink {
 public:
  static Result<std::shared_ptr<MemoryBusLink>> Create(std::shared_ptr<ClusterBus> bus,
                                                       std::string node);
  std::string_view node() const override;
  bool connected() const override;
  Task<Result<void>> Send(const Envelope& frame) override;
  std::size_t max_frame_bytes() const override;

 private:
  MemoryBusLink(std::shared_ptr<ClusterBus> bus, std::string node);

  std::shared_ptr<ClusterBus> bus_;
  std::string node_;
};

/// 订阅本节点频道，把收到的字节解码成 `Envelope` 注入 `ClusterRouter`。
///
/// payload 必须是**恰好一帧**（`DecodeFrame` 吃掉全部字节）；坏帧只计数丢弃，
/// 不把总线连接搞挂——pub/sub 上出现垃圾字节时，断线重连只会丢掉更多合法帧。
class UVPP_API ClusterBusInbox final : public std::enable_shared_from_this<ClusterBusInbox> {
 public:
  static Result<std::shared_ptr<ClusterBusInbox>> Create(std::shared_ptr<ClusterBus> bus,
                                                         std::string node,
                                                         std::shared_ptr<ClusterRouter> router);

  std::uint64_t received() const noexcept { return received_; }
  std::uint64_t malformed() const noexcept { return malformed_; }
  std::uint64_t injected() const noexcept { return injected_; }
  bool attached() const noexcept { return attached_; }

 private:
  struct State {
    std::weak_ptr<ClusterRouter> router;
    std::weak_ptr<ClusterBusInbox> inbox;
  };

  ClusterBusInbox(std::shared_ptr<ClusterBus> bus, std::string node,
                  std::shared_ptr<ClusterRouter> router);
  static Task<void> OnPayload(std::shared_ptr<State> state, std::string payload);

  std::shared_ptr<ClusterBus> bus_;
  std::string node_;
  bool attached_ = false;
  std::uint64_t received_ = 0;
  std::uint64_t malformed_ = 0;
  std::uint64_t injected_ = 0;
};

// ---------------------------------------------------------------------------
// 共享离线队列（`sig:offline:{client}`）
// ---------------------------------------------------------------------------

/// 内存版：上限 200 条（超了丢最旧）、TTL 15 min（按入队时间过滤）。
/// 非线程安全：按"一个 loop 一个实例"用，与 `MemoryRoutingStore` 同一约定。
class UVPP_API MemoryOfflineStore final : public OfflineStore {
 public:
  explicit MemoryOfflineStore(std::size_t limit = kClusterOfflineLimit,
                              std::chrono::milliseconds ttl = kClusterOfflineTtl);

  Task<Result<void>> Push(const ClientId& client, const Envelope& frame) override;
  Task<Result<std::vector<Envelope>>> Replay(const ClientId& client,
                                             std::size_t limit) override;
  Task<Result<void>> Clear(const ClientId& client) override;

  /// 当前（未过期的）条数；测试与指标用。
  std::size_t Size(const ClientId& client);
  std::size_t total_clients() const noexcept { return entries_.size(); }

 private:
  struct Entry {
    Envelope frame;
    std::chrono::steady_clock::time_point at;
  };
  void Expire(const ClientId& client, std::chrono::steady_clock::time_point now);

  std::size_t limit_;
  std::chrono::milliseconds ttl_;
  std::map<ClientId, std::deque<Entry>> entries_;
};

// ---------------------------------------------------------------------------
// Redis 介质（仅 UVPP_HAS_REDIS=1）
// ---------------------------------------------------------------------------

#if UVPP_HAS_REDIS

/// 与 `registry::RedisCommandExecutor` 同一形状：只暴露一条命令的执行，方便假件注入。
class UVPP_API RedisCommandExecutor {
 public:
  virtual ~RedisCommandExecutor() = default;
  virtual Task<Result<store::redis::Reply>> Execute(const store::redis::Command& command) = 0;
};

class UVPP_API ClientRedisExecutor final : public RedisCommandExecutor {
 public:
  explicit ClientRedisExecutor(std::shared_ptr<store::redis::Client> client)
      : client_(std::move(client)) {}
  Task<Result<store::redis::Reply>> Execute(const store::redis::Command& command) override;

 private:
  std::shared_ptr<store::redis::Client> client_;
};

/// `sig:route:{client}` = node_id（TTL）+ `sig:sess:{session}` = client_hex（清理索引）。
class UVPP_API RedisRoutingStore final : public RoutingStore {
 public:
  static std::shared_ptr<RedisRoutingStore> Create(std::shared_ptr<RedisCommandExecutor> executor,
                                                   ClusterKeys keys = {});
  static std::shared_ptr<RedisRoutingStore> Create(std::shared_ptr<store::redis::Client> client,
                                                   ClusterKeys keys = {});

  Task<Result<void>> Upsert(const SessionRecord& record) override;
  Task<Result<SessionRecord>> Lookup(const ClientId& id) override;
  Task<Result<void>> Touch(const ClientId& id, std::chrono::milliseconds ttl) override;
  Task<Result<void>> Remove(const SessionId& session) override;

  const ClusterKeys& keys() const noexcept { return keys_; }

 private:
  RedisRoutingStore(std::shared_ptr<RedisCommandExecutor> executor, ClusterKeys keys);
  Task<Result<store::redis::Reply>> Exec(const store::redis::Command& command);

  std::shared_ptr<RedisCommandExecutor> executor_;
  ClusterKeys keys_;
};

/// `sig:offline:{client}` LIST：RPUSH 尾插、LTRIM 保最后 `limit_` 条、PEXPIRE 刷新 TTL。
class UVPP_API RedisOfflineStore final : public OfflineStore {
 public:
  static std::shared_ptr<RedisOfflineStore> Create(std::shared_ptr<RedisCommandExecutor> executor,
                                                   ClusterKeys keys = {},
                                                   std::size_t limit = kClusterOfflineLimit,
                                                   std::chrono::milliseconds ttl = kClusterOfflineTtl);
  static std::shared_ptr<RedisOfflineStore> Create(std::shared_ptr<store::redis::Client> client,
                                                   ClusterKeys keys = {},
                                                   std::size_t limit = kClusterOfflineLimit,
                                                   std::chrono::milliseconds ttl = kClusterOfflineTtl);

  Task<Result<void>> Push(const ClientId& client, const Envelope& frame) override;
  Task<Result<std::vector<Envelope>>> Replay(const ClientId& client,
                                             std::size_t limit) override;
  Task<Result<void>> Clear(const ClientId& client) override;

  const ClusterKeys& keys() const noexcept { return keys_; }

 private:
  RedisOfflineStore(std::shared_ptr<RedisCommandExecutor> executor, ClusterKeys keys,
                    std::size_t limit, std::chrono::milliseconds ttl);
  Task<Result<store::redis::Reply>> Exec(const store::redis::Command& command);

  std::shared_ptr<RedisCommandExecutor> executor_;
  ClusterKeys keys_;
  std::size_t limit_;
  std::chrono::milliseconds ttl_;
};

/// `PeerLink` 的 Redis 版：`Send` = `PUBLISH sig:bus:{target} <Envelope 字节>`。
class UVPP_API RedisBusLink final : public PeerLink {
 public:
  static Result<std::shared_ptr<RedisBusLink>> Create(
      std::shared_ptr<RedisCommandExecutor> executor, std::string target_node,
      ClusterKeys keys = {});

  std::string_view node() const override { return node_; }
  bool connected() const override { return executor_ != nullptr; }
  Task<Result<void>> Send(const Envelope& frame) override;
  std::size_t max_frame_bytes() const override;

 private:
  RedisBusLink(std::shared_ptr<RedisCommandExecutor> executor, std::string target_node,
               ClusterKeys keys);

  std::shared_ptr<RedisCommandExecutor> executor_;
  std::string node_;
  ClusterKeys keys_;
};

/// 订阅泵：把 `Subscriber` 收到的 `kMessage` 交给 |deliver|，直到 token 取消或断线。
/// `UV_EOF` 返回错误（由上层重连/Reattach）；`kSubscribe`/`kUnsubscribe`/`kPong` 跳过。
Task<Result<void>> RunBusSubscriber(std::shared_ptr<store::redis::Subscriber> subscriber,
                                    std::string channel, ClusterBus::Deliver deliver,
                                    CancelToken token = {});

// ---------------------------------------------------------------------------
// 发 + 收都在的 Redis 总线（L9 第十八片）
// ---------------------------------------------------------------------------

/// `ClusterBus` 的 Redis 实现：**同一类里同时给出"发"和"收"**。
///
/// 之前只有两块碎片：`RedisBusLink` 只解决"发"（`PeerLink::Send` 用，没有订阅端），
/// `MemoryBus` 只在单进程里成立。跨节点 push 帧要真的出进程，就必须有一条两端都在的实现，
/// 于是有它：
///
///   * `Publish(node, payload)` → `PUBLISH <channel_prefix><node> <payload>`；
///     返回值记账订阅者数（0 = 没有节点在听，属正常，不是错误）。
///   * `Subscribe(node, deliver)` → 记 handler + 写 `SUBSCRIBE <channel_prefix><node>`；
///   * `Run()` = 一条泵读 `Next()`，按**频道**把帧派给对应 handler——多个频道共用一次读取，
///     不为每条频道开一条连接；
///   * `RunForever(dialer, policy)` = 断线退避重拨 + `Reattach` 重放订阅，退避策略直接复用
///     `KickReconnectOptions`/`KickReconnectDelay`（pub/sub 通道的性子都一样，别再造一套）；
///     `Reattach` 之后还会补一遍"handler 里有、Subscriber 表里没有"的频道——
///     首次 `SUBSCRIBE` 写失败时那条订阅就只剩 handler，补这一步才不会再漏。
///
/// **写与读不串行**：`Subscriber::Subscribe` 只写命令、不等回复（确认帧由 `Run()` 当
/// 非消息帧跳过），所以泵跑着的时候补订阅是安全的；`Subscribe()` 内部用 `Spawn` 落这条
/// 命令并记 `subscribe_failures`，不去阻塞调用方。
///
/// **`subscriber` 可以为空**：那就只是一条发布端（等价 `KickPublisher` 的用法），
/// `Run()`/`RunForever()` 返回 `UV_EINVAL`。测试里不必为了验 `PUBLISH` 造一个真订阅连接。
struct UVPP_API RedisClusterBusOptions {
  /// 频道名 = `channel_prefix + node`。会话信封用 `sig:bus:`，房间扇出帧用 `sig:push:`。
  std::string channel_prefix = "sig:bus:";
  /// 单条 payload 上限；超过 `PUBLISH` 直接拒绝（Redis 自己也会拒，早失败更好定位）。
  std::size_t max_payload_bytes = 1024 * 1024;
};

struct UVPP_API RedisClusterBusStats {
  std::uint64_t published = 0;
  std::uint64_t publish_failures = 0;
  /// 最近一次成功 `PUBLISH` 的订阅者数（pub/sub 的"几个人在听"）。
  std::uint64_t publish_subscribers = 0;
  /// 泵收到的消息帧数（不含订阅确认/PONG）。
  std::uint64_t frames = 0;
  /// 频道没有对应 handler（订阅被删/别人发的频道）：丢弃并计数，不摘订阅。
  std::uint64_t unrouted = 0;
  std::uint64_t subscribe_failures = 0;
  std::uint64_t unsubscribe_failures = 0;
  std::uint64_t reconnects = 0;
  std::uint64_t dial_failures = 0;
};

class UVPP_API RedisClusterBus final : public ClusterBus,
                                       public std::enable_shared_from_this<RedisClusterBus> {
 public:
  /// 换一条新连接（握手由 `Reattach` 内部完成）。与 `KickSubscriber::Dialer` 同形。
  using Dialer = std::function<Task<Result<std::shared_ptr<store::redis::Connection>>>()>;

  /// `loop` 供 `Subscribe()` 落 SUBSCRIBE 命令用；为空时只登记 handler 不写命令。
  /// `subscriber` 为空 = 发布端 only（`Run()` 不可用）。
  static Result<std::shared_ptr<RedisClusterBus>> Create(
      Loop* loop, std::shared_ptr<RedisCommandExecutor> executor,
      std::shared_ptr<store::redis::Subscriber> subscriber,
      RedisClusterBusOptions options = {});

  Task<Result<void>> Publish(std::string_view node, std::string_view payload) override;
  void Subscribe(std::string_view node, Deliver on_payload) override;
  void Unsubscribe(std::string_view node) override;

  /// 频道名（`channel_prefix + node`）。
  std::string Channel(std::string_view node) const;

  /// 泵：读到断线（`UV_EOF`）或取消为止。`token` 为空时用内部的取消源。
  Task<Result<void>> Run(CancelToken token = {});
  /// 运行期挂上订阅连接：Redis 往往比进程晚起来，`Create()` 时还拨不出来。
  /// 挂上后立刻补订阅所有已登记 handler 的频道（`Subscribe` 早期只登记、没写命令）。
  /// 已经挂过返回 `UV_EALREADY`（要换连接用 `RunForever` 的 `Reattach`）。
  Task<Result<void>> AttachSubscriber(std::shared_ptr<store::redis::Subscriber> subscriber);
  /// 断线自愈版：按 |policy| 退避、`dialer` 换连接、`Reattach` 重放订阅后继续读。
  /// `UV_ECANCELED` 视为主动收尾直接返回；`max_attempts` 用尽则回最后一次底层错误。
  Task<Result<void>> RunForever(Dialer dialer, KickReconnectOptions policy = {},
                                CancelToken token = {});
  /// 取消内部泵（供 `Run()` 无参调用方收尾；`RunForever` 用调用方的 token）。
  void Stop();

  /// 单测与泵共用的入口：按 |channel| 把一帧派给它注册的 handler。
  Task<void> DispatchFrame(std::string_view channel, std::string_view payload);

  const RedisClusterBusOptions& options() const noexcept { return options_; }
  const RedisClusterBusStats& stats() const noexcept { return stats_; }
  std::size_t handler_count() const noexcept { return handlers_.size(); }
  bool subscribed() const noexcept { return subscriber_ != nullptr; }

 private:
  RedisClusterBus(Loop* loop, std::shared_ptr<RedisCommandExecutor> executor,
                  std::shared_ptr<store::redis::Subscriber> subscriber,
                  RedisClusterBusOptions options);
  Task<void> WriteSubscribe(std::shared_ptr<RedisClusterBus> self, std::string channel);
  Task<void> WriteUnsubscribe(std::shared_ptr<RedisClusterBus> self, std::string channel);
  /// `Reattach` 之后补齐"handler 有、Subscriber 表里没有"的频道。
  Task<void> EnsureSubscriptions();

  Loop* loop_ = nullptr;
  std::shared_ptr<RedisCommandExecutor> executor_;
  std::shared_ptr<store::redis::Subscriber> subscriber_;
  RedisClusterBusOptions options_;
  std::map<std::string, Deliver, std::less<>> handlers_;
  RedisClusterBusStats stats_;
  CancelSource cancel_;
};

#endif  // UVPP_HAS_REDIS

// ---------------------------------------------------------------------------
// 容量准入与优雅排空
// ---------------------------------------------------------------------------

struct UVPP_API NodeCapacity {
  std::string node;
  std::size_t connections = 0;
  std::size_t capacity = 0;  ///< 0 = 不限容量（本节点视为未满）
};

/// 容量准入：本节点未满（或 capacity == 0）返回空串（留在本节点）；本节点满则在候选
/// 里选"利用率最低且还有余量"的节点。没有可用节点也返回空串——不新增直接拒绝路径，
/// 调用方按既有策略处理（排队/稍后重试）。
UVPP_API std::string SelectAdmissionTarget(const NodeCapacity& local,
                                           const std::vector<NodeCapacity>& candidates);

struct UVPP_API DrainOptions {
  /// 固定重定向目标；空则对每个客户端调用 |pick_target|。
  std::string redirect_to;
  std::function<std::string(const ClientId&)> pick_target;
  /// 摘注册（registry/负载均衡）：排空第一步，之后新连接不再被送到本节点。
  std::function<void()> on_deregister;
  std::chrono::milliseconds timeout{kClusterDrainTimeout};
  std::chrono::milliseconds poll{50};
};

struct UVPP_API DrainReport {
  bool deregistered = false;
  std::size_t redirected = 0;  ///< 已发 policy{reconnect_to} + bye{kMigrate}
  std::size_t failed = 0;      ///< 选不到目标或 Migrate 失败
  std::size_t remaining = 0;   ///< 超时/结束时仍在线的会话数
  bool timed_out = false;
};

/// 优雅排空（SIGTERM 路径）：摘注册 → 逐个重定向 → 等 in-flight 归零（≤ 10 s）。
/// 不调用 `Server::Shutdown()`：客户端要先收到新节点地址，而不是 `bye{kShutdown}`。
class UVPP_API ClusterDrainer {
 public:
  static Task<Result<DrainReport>> Drain(Server& server, DrainOptions options = {});
};

}  // namespace signaling
}  // namespace uvpp